#ifndef WORKER_POOL_H
#define WORKER_POOL_H

// Threads that run slow jobs (password hashing, database writes) so the event loop doesn't wait.
//
// A job runs on a worker and returns a "finish" function, which is handed to `post` to be run on
// the event loop thread. So a job may use the thread-safe classes (GameManager, Game, Ledger,
// UserStore), and anything that touches sockets or `clients` belongs in the finish function.
//
// With one thread, jobs run strictly in the order they were submitted.

#include <condition_variable>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

class WorkerPool {
public:
    using Finish = std::function<void()>;
    using Job    = std::function<Finish()>;

    // on_start runs once on each new thread
    WorkerPool(int threads, std::function<void(Finish)> post, std::function<void()> on_start = {})
        : m_post(std::move(post)) {
        for (int i = 0; i < threads; ++i) {
            m_threads.emplace_back([this, on_start] {
                if (on_start) on_start();
                run();
            });
        }
    }

    // Finishes every job already submitted, then stops
    ~WorkerPool() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_wake.notify_all();
        for (std::thread& t : m_threads) t.join();
    }

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    void submit(Job job) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_jobs.push(std::move(job));
        }
        m_wake.notify_one();
    }

private:
    void run() {
        while (true) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_stopping || !m_jobs.empty(); });
                if (m_jobs.empty()) return;   // stopping, and nothing left to do
                job = std::move(m_jobs.front());
                m_jobs.pop();
            }
            // Run it with the lock released, so other workers can take jobs meanwhile. An exception
            // escaping a thread would end the whole program, so it stops here.
            try {
                if (Finish finish = job()) m_post(std::move(finish));
            } catch (const std::exception& e) {
                std::cerr << "worker: job failed: " << e.what() << std::endl;
            }
        }
    }

    std::mutex m_mutex;                  // protects m_jobs and m_stopping
    std::condition_variable m_wake;
    std::queue<Job> m_jobs;
    bool m_stopping = false;
    std::function<void(Finish)> m_post;
    std::vector<std::thread> m_threads;  // last, so everything above exists before a thread starts
};

#endif
