#include <chrono>
#include <condition_variable>
#include <curl/curl.h>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <print>
#include <queue>
#include <random>
#include <saucer/smartview.hpp>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

// --- Your TaskScheduler ---
class TaskScheduler {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;
    using TaskFn = std::move_only_function<void()>;

    TaskScheduler() : worker_([this](std::stop_token st) { run(st); }) {}
    ~TaskScheduler() = default;

    void schedule_every(std::string name, Duration interval, TaskFn func) {
        {
            std::scoped_lock lock(mtx_);
            tasks_.push(ScheduledTask{
                .next_run = Clock::now() + interval,
                .interval = interval,
                .name = std::move(name),
                .func = std::make_shared<TaskFn>(std::move(func))
            });
        }
        cv_.notify_one();
    }

private:
    struct ScheduledTask {
        TimePoint next_run;
        Duration interval;
        std::string name;
        std::shared_ptr<TaskFn> func;

        bool operator>(const ScheduledTask& other) const {
            return next_run > other.next_run;
        }
    };

    void run(std::stop_token st) {
        std::unique_lock lock(mtx_);
        while (!st.stop_requested()) {
            if (tasks_.empty()) {
                cv_.wait(lock, st, [this] { return !tasks_.empty(); });
                continue;
            }

            auto next_deadline = tasks_.top().next_run;
            if (cv_.wait_until(lock, st, next_deadline, [] { return false; })) {
                continue;
            }
            if (st.stop_requested()) break;

            const auto now = Clock::now();
            if (tasks_.top().next_run <= now) {
                ScheduledTask current = std::move(const_cast<ScheduledTask&>(tasks_.top()));
                tasks_.pop();

                while (current.next_run <= now) {
                    current.next_run += current.interval;
                }
                tasks_.push(current);

                lock.unlock();
                try {
                    (*current.func)();
                } catch (const std::exception& e) {
                    std::println(stderr, "[Error] Task '{}' threw: {}", current.name, e.what());
                }
                lock.lock();
            }
        }
    }

    std::mutex mtx_;
    std::condition_variable_any cv_;
    std::priority_queue<ScheduledTask, std::vector<ScheduledTask>, std::greater<>> tasks_;
    std::jthread worker_;
};

// --- Thread-Safe Shared Farm State ---
struct FarmState {
    double temperature_c = 22.4;
    double moisture_pct = 54.0;
    double outdoor_temp_c = 19.5;
    std::string weather_summary = "Partly Cloudy";
    std::string last_updated = "Initializing...";
};

class FarmMonitorStore {
public:
    void set_temperature(double temp_c) {
        std::scoped_lock lock(mtx_);
        state_.temperature_c = temp_c;
        touch_timestamp();
    }

    void set_moisture(double pct) {
        std::scoped_lock lock(mtx_);
        state_.moisture_pct = pct;
        touch_timestamp();
    }

    void set_weather(double outdoor_c, std::string summary) {
        std::scoped_lock lock(mtx_);
        state_.outdoor_temp_c = outdoor_c;
        state_.weather_summary = std::move(summary);
        touch_timestamp();
    }

    // Serialize cleanly to JSON for the Saucer frontend
    std::string to_json() const {
        std::scoped_lock lock(mtx_);
        return std::format(
            R"({{"temperature_c":{:.1f},"moisture_pct":{:.1f},"outdoor_temp_c":{:.1f},"weather_summary":"{}","last_updated":"{}"}})",
            state_.temperature_c,
            state_.moisture_pct,
            state_.outdoor_temp_c,
            state_.weather_summary,
            state_.last_updated
        );
    }

private:
    void touch_timestamp() {
        auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        state_.last_updated = std::format("{:%H:%M:%S} UTC", now);
    }

    mutable std::mutex mtx_;
    FarmState state_;
};

// --- Simple libcurl helper for weather API ---
size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

bool fetch_weather_from_api(double& out_temp, std::string& out_desc) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;

    std::string response;
    // Open-Meteo free endpoint (no API key required)
    const char* url = "https://api.open-meteo.com/v1/forecast?latitude=37.3382&longitude=-121.8863&current=temperature_2m,weather_code";

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || response.empty()) return false;

    // Lightweight parse of `"temperature_2m":18.4` from Open-Meteo JSON
    if (auto pos = response.find("\"temperature_2m\":"); pos != std::string::npos) {
        pos += 17;
        out_temp = std::stod(response.substr(pos));
        out_desc = "Clear / Live Feed";
        return true;
    }
    return false;
}

// --- Saucer Application Entry ---
coco::stray start(saucer::application* app) {
    auto window = saucer::window::create(app).value();
    auto webview = saucer::smartview::create({.window = window});

    window->set_title("Raspberry Pi 5 — Smart Farm Monitor");
    window->set_size({.w = 900, .h = 540});

    FarmMonitorStore store;
    TaskScheduler scheduler;

    // Task 1: Read Greenhouse Temperature every 1 second (replace with /dev/i2c-1 BME280 read)
    scheduler.schedule_every("TempSensor", 1s, [&store, gen = std::mt19937{42}]() mutable {
        std::uniform_real_distribution<double> dist(21.5, 24.8);
        store.set_temperature(dist(gen));
    });

    // Task 2: Read Soil Moisture every 2 seconds (replace with ADS1115 ADC read)
    scheduler.schedule_every("MoistureSensor", 2s, [&store, gen = std::mt19937{99}]() mutable {
        std::uniform_real_distribution<double> dist(48.0, 62.5);
        store.set_moisture(dist(gen));
    });

    // Task 3: Fetch Outdoor Weather every 30 seconds
    scheduler.schedule_every("WeatherService", 30s, [&store]() {
        double temp = 0.0;
        std::string summary;
        if (fetch_weather_from_api(temp, summary)) {
            store.set_weather(temp, std::move(summary));
        } else {
            store.set_weather(19.0, "Offline (Cached)");
        }
    });

    // Expose C++ getter to JavaScript frontend
    webview->expose("get_farm_state", [&store]() -> std::string {
        return store.to_json();
    });

    auto page = saucer::url::from("index.html");
    if (!page.has_value()) {
        std::println(stderr, "Failed to load index.html: {}", page.error());
        co_return;
    }

    webview->set_url(page.value());
    window->show();

    co_await app->finish();
}

int main() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    int rc = saucer::application::create({.id = "com.farm.monitor"})->run(start);
    curl_global_cleanup();
    return rc;
}
