// Generic single-slot asynchronous boundary writer queue.
// Payload saving, SQLite connection lifetime and self-heal belong to SaveFn.
#pragma once

#include <kv_prefix_store/types.hpp>

#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace kv_prefix_store {

template <class SaveFn, Token TokenT = std::int32_t,
          Annex AnnexT = std::pair<std::int64_t, std::uint64_t>,
          class IdentityT = Identity>
class AsyncBoundaryWriter {
public:
    struct Job {
        std::filesystem::path root;
        IdentityT ex;
        std::vector<TokenT> tokens;
        std::vector<AnnexT> annex;
        Blobs payload;
        std::string parent_rid;
        std::size_t block = 0;
    };

    // SaveFn(const Job&, std::string& rid, std::string& err) -> bool
    explicit AsyncBoundaryWriter(SaveFn save)
        : save_(std::move(save)), th_([this] { run(); }) {}
    ~AsyncBoundaryWriter() { stop(); }
    AsyncBoundaryWriter(const AsyncBoundaryWriter&) = delete;
    AsyncBoundaryWriter& operator=(const AsyncBoundaryWriter&) = delete;

    bool busy() {
        std::lock_guard<std::mutex> lk(mu_);
        return busy_;
    }

    bool submit(Job job) {
        std::lock_guard<std::mutex> lk(mu_);
        if (busy_ || stop_) return false;
        job_ = std::move(job);
        busy_ = true;
        have_ = false;
        ok_ = false;
        rid_.clear();
        err_.clear();
        cv_.notify_all();
        return true;
    }

    bool wait(std::string& rid, std::string& err, bool& had) {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this] { return !busy_; });
        rid = rid_;
        err = err_;
        had = have_;
        if (!have_) return true;
        have_ = false;
        return ok_;
    }

    std::size_t last_len() {
        std::lock_guard<std::mutex> lk(mu_);
        return len_;
    }

private:
    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }

    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stop_ || busy_; });
                if (stop_ && !busy_) return;
                job = std::move(job_);
            }
            bool ok = false;
            bool stop_now = false;
            std::string rid, err;
            try {
                ok = save_(job, rid, err);
            } catch (const std::exception& e) {
                err = e.what();
            } catch (...) {
                err = "unknown boundary writer failure";
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                busy_ = false;
                have_ = true;
                ok_ = ok;
                len_ = job.tokens.size();
                rid_ = std::move(rid);
                err_ = std::move(err);
                stop_now = stop_;
            }
            cv_.notify_all();
            if (stop_now) return;
        }
    }

    SaveFn save_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool busy_ = false, stop_ = false, ok_ = false, have_ = false;
    std::string rid_, err_;
    std::size_t len_ = 0;
    Job job_;
    std::thread th_;
};

}  // namespace kv_prefix_store
