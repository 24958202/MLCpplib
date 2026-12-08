/*
    c++23 timer example

*/

#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <mutex>
#include <print> // C++23
#include <queue>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

class TaskScheduler {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;
    using TaskFn = std::move_only_function<void()>; // C++23: supports move-only lambdas

    TaskScheduler() : worker_([this](std::stop_token st) { run(st); }) {}

    // Destructor automatically requests stop and joins worker_ via std::jthread
    ~TaskScheduler() = default;

    // Schedule a recurring task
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
        cv_.notify_one(); // Wake up the scheduler thread to recalculate earliest deadline
    }

private:
    struct ScheduledTask {
        TimePoint next_run;
        Duration interval;
        std::string name;
        std::shared_ptr<TaskFn> func;

        // Min-heap comparator: earliest next_run stays at the top
        bool operator>(const ScheduledTask& other) const {
            return next_run > other.next_run;
        }
    };

    void run(std::stop_token st) {
        std::unique_lock lock(mtx_);

        while (!st.stop_requested()) {
            if (tasks_.empty()) {
                // Sleep cleanly until a task is added or stop is requested
                cv_.wait(lock, st, [this] { return !tasks_.empty(); });
                continue;
            }

            auto next_deadline = tasks_.top().next_run;

            // Sleep until the earliest task is due, OR a new task is added, OR shutdown occurs
            if (cv_.wait_until(lock, st, next_deadline, [] { return false; })) {
                continue; 
            }

            if (st.stop_requested()) break;

            // Check if the top task is actually due (handles spurious wakeups or newly inserted earlier tasks)
            const auto now = Clock::now();
            if (tasks_.top().next_run <= now) {
                ScheduledTask current = std::move(const_cast<ScheduledTask&>(tasks_.top()));
                tasks_.pop();

                // Schedule next run BEFORE executing to prevent time drift
                // (If a task took 5s, it still runs on the exact grid, or use `now + interval` for fixed-delay)
                current.next_run += current.interval;
                tasks_.push(current);

                // Unlock mutex while running the task so new tasks can still be scheduled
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
    std::condition_variable_any cv_; // Works seamlessly with std::stop_token
    std::priority_queue<ScheduledTask, std::vector<ScheduledTask>, std::greater<>> tasks_;
    std::jthread worker_;
};

int main() {
    TaskScheduler scheduler;

    // Using milliseconds here so you can see output; works identically for 50'000'000s
    scheduler.schedule_every("Task 1", 500ms, [] {
        std::println("Running Task 1");
    });

    scheduler.schedule_every("Task 2", 1200ms, [] {
        std::println("Running Task 2");
    });

    scheduler.schedule_every("Long Task", 50'000'000s, [] {
        std::println("Running 578-day task");
    });

    std::this_thread::sleep_for(3s);
    // Exiting main() cleanly stops the thread immediately—does NOT wait 50 million seconds!
    return 0;
}



/*
    Write files example
*/

#include <chrono>
#include <fstream>
#include <iostream>
#include <mutex>
#include <print>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;

class SharedFileLogger {
public:
    explicit SharedFileLogger(const std::string& filename)
        : file_(filename, std::ios::app) {
        if (!file_.is_open()) {
            throw std::runtime_error("Failed to open log file");
        }
    }

    void writeLine(std::string_view taskName, int iteration) {
        // Lock ONLY during the actual write operation, never during sleep_for()
        std::scoped_lock lock(mtx_);
        std::println(file_, "[{}] iteration={}", taskName, iteration);
        file_.flush(); // Ensure data is pushed to OS buffers
    }

private:
    std::mutex mtx_;
    std::ofstream file_;
};

void task1(std::stop_token st, SharedFileLogger& logger) {
    int count = 0;
    while (!st.stop_requested()) {
        logger.writeLine("Task1", ++count);
        std::this_thread::sleep_for(500ms); // Yields CPU; Task2 does NOT wait for this
    }
}

void task2(std::stop_token st, SharedFileLogger& logger) {
    int count = 0;
    while (!st.stop_requested()) {
        logger.writeLine("Task2", ++count);
        std::this_thread::sleep_for(200ms);
    }
}

int main() {
    SharedFileLogger logger("shared_output.log");

    // std::jthread automatically requests stop and joins on destruction
    std::jthread t1(task1, std::ref(logger));
    std::jthread t2(task2, std::ref(logger));

    std::this_thread::sleep_for(2s);
    // Exiting main automatically stops and joins t1 and t2 cleanly
}


/*
    Both file & sqlite db

*/

#include <chrono>
#include <fstream>
#include <iostream>
#include <mutex>
#include <print>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;

class SharedFileLogger {
public:
    explicit SharedFileLogger(const std::string& filename)
        : file_(filename, std::ios::app) {
        if (!file_.is_open()) {
            throw std::runtime_error("Failed to open log file: " + filename);
        }
    }

    SharedFileLogger(const SharedFileLogger&) = delete;
    SharedFileLogger& operator=(const SharedFileLogger&) = delete;

    void writeLine(std::string_view taskName, int iteration) {
        std::scoped_lock lock(mtx_);
        std::println(file_, "[{}] iteration={}", taskName, iteration);
        file_.flush();
    }

private:
    std::mutex mtx_;
    std::ofstream file_;
};

class SharedDatabase {
public:
    explicit SharedDatabase(const std::string& dbPath) {
        if (sqlite3_open(dbPath.c_str(), &db_) != SQLITE_OK) {
            std::string err = db_ ? sqlite3_errmsg(db_) : "Failed to allocate sqlite3 handle";
            if (db_) sqlite3_close(db_);
            throw std::runtime_error(err);
        }

        sqlite3_busy_timeout(db_, 2000);
        exec("PRAGMA journal_mode=WAL;");
        exec("PRAGMA synchronous=NORMAL;");
        exec("CREATE TABLE IF NOT EXISTS task_logs ("
             "id INTEGER PRIMARY KEY AUTOINCREMENT, "
             "task_name TEXT NOT NULL, "
             "value INTEGER NOT NULL, "
             "created_at TEXT DEFAULT (datetime('now'))"
             ");");

        const char* insertSql = "INSERT INTO task_logs (task_name, value) VALUES (?, ?);";
        if (sqlite3_prepare_v2(db_, insertSql, -1, &insertStmt_, nullptr) != SQLITE_OK) {
            std::string err = sqlite3_errmsg(db_);
            sqlite3_close(db_);
            throw std::runtime_error(err);
        }
    }

    ~SharedDatabase() {
        if (insertStmt_) sqlite3_finalize(insertStmt_);
        if (db_) sqlite3_close(db_);
    }

    SharedDatabase(const SharedDatabase&) = delete;
    SharedDatabase& operator=(const SharedDatabase&) = delete;

    void insertRecord(std::string_view taskName, int value) {
        std::scoped_lock lock(mtx_);

        sqlite3_reset(insertStmt_);
        sqlite3_clear_bindings(insertStmt_);

        sqlite3_bind_text(
            insertStmt_,
            1,
            taskName.data(),
            static_cast<int>(taskName.size()),
            SQLITE_TRANSIENT
        );
        sqlite3_bind_int(insertStmt_, 2, value);

        if (sqlite3_step(insertStmt_) != SQLITE_DONE) {
            std::println(stderr, "SQLite insert error: {}", sqlite3_errmsg(db_));
        }
    }

private:
    void exec(const char* sql) {
        char* errMsg = nullptr;
        if (sqlite3_exec(db_, sql, nullptr, nullptr, &errMsg) != SQLITE_OK) {
            std::string err = errMsg ? errMsg : "Unknown SQLite error";
            sqlite3_free(errMsg);
            throw std::runtime_error(err);
        }
    }

    sqlite3* db_ = nullptr;
    sqlite3_stmt* insertStmt_ = nullptr;
    std::mutex mtx_;
};

void task1(std::stop_token st, SharedFileLogger& logger, SharedDatabase& db) {
    int count = 0;
    while (!st.stop_requested()) {
        ++count;
        logger.writeLine("Task1", count);
        db.insertRecord("Task1", count);
        std::println("Task1 wrote iteration {}", count);

        // Non-blocking sleep for Task2: Task1 yields the CPU immediately
        std::this_thread::sleep_for(500ms);
    }
}

void task2(std::stop_token st, SharedFileLogger& logger, SharedDatabase& db) {
    int count = 100;
    while (!st.stop_requested()) {
        ++count;
        logger.writeLine("Task2", count);
        db.insertRecord("Task2", count);
        std::println("Task2 wrote iteration {}", count);

        std::this_thread::sleep_for(200ms);
    }
}

int main() {
    try {
        SharedFileLogger logger("shared_output.log");
        SharedDatabase db("tasks.db");

        std::jthread t1(task1, std::ref(logger), std::ref(db));
        std::jthread t2(task2, std::ref(logger), std::ref(db));

        // Let both tasks run concurrently for 2 seconds
        std::this_thread::sleep_for(2s);

        // Request both threads to stop and wait for clean exit before destructors run
        t1.request_stop();
        t2.request_stop();
        t1.join();
        t2.join();

        std::println("Done. Check 'shared_output.log' and 'tasks.db'.");
    } catch (const std::exception& ex) {
        std::println(stderr, "Fatal error: {}", ex.what());
        return 1;
    }

    return 0;
}
