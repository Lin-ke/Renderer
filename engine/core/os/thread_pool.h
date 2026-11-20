#pragma once

#include "engine/core/utils/profile_session.h"
#include <vector>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <future>
#include <concepts>
#include <memory>
#include <optional>

class ThreadPool {
public:
    static int get_thread_id() {
        static thread_local int id = next_id_++;
        return id;
    }

    explicit ThreadPool(size_t thread_count);
    size_t worker_count() const { return workers_.size(); }
    
    ~ThreadPool() {
        {
            std::unique_lock lock(queue_mutex_);
            stop_flag_ = true;
        }
        condition_.notify_all();
    }
    
    template<class F, class... Args>
    requires std::invocable<F, Args...>
    auto enqueue(F&& f, Args&&... args) -> std::future<std::invoke_result_t<F, Args...>> {
        using return_type = std::invoke_result_t<F, Args...>;
        
        const auto profile_context = ProfileSession::context();
        auto task = std::make_shared<std::packaged_task<return_type()>>(
            [profile_context, func = std::forward<F>(f), ...args = std::forward<Args>(args)]() mutable {
                ProfileContextScope profile_scope(profile_context);
                return func(std::forward<decltype(args)>(args)...);
            });

        std::future<return_type> res = task->get_future();
        {
            std::unique_lock lock(queue_mutex_);
            if (stop_flag_) {
                lock.unlock();
                (*task)(); 
                return res;
            }
            
            tasks_.emplace([task]() { (*task)(); });
        }
        condition_.notify_one();
        return res;
    }
    
private:
    std::queue<std::function<void()>> tasks_;
    std::mutex queue_mutex_;
    std::condition_variable condition_;
    bool stop_flag_ = false;
    std::vector<std::jthread> workers_;
    static std::atomic<int> next_id_;
};
