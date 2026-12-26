// std::shared_mutex's out-of-line part: iOS 7's libc++ predates it (Turnip's autotune uses it). The members are
// declared by the SDK's <shared_mutex>; this is the classic two-gate reader/writer lock over them.
#include <mutex>
#include <shared_mutex>

_LIBCPP_BEGIN_NAMESPACE_STD

__shared_mutex_base::__shared_mutex_base() : __state_(0) {}

void __shared_mutex_base::lock() {
    unique_lock<mutex> lk(__mut_);
    while (__state_ & __write_entered_)
        __gate1_.wait(lk);
    __state_ |= __write_entered_;
    while (__state_ & __n_readers_)
        __gate2_.wait(lk);
}

void __shared_mutex_base::unlock() {
    lock_guard<mutex> lk(__mut_);
    __state_ = 0;
    __gate1_.notify_all();
}

void __shared_mutex_base::lock_shared() {
    unique_lock<mutex> lk(__mut_);
    while ((__state_ & __write_entered_) || (__state_ & __n_readers_) == __n_readers_)
        __gate1_.wait(lk);
    unsigned readers = (__state_ & __n_readers_) + 1;
    __state_ &= ~__n_readers_;
    __state_ |= readers;
}

void __shared_mutex_base::unlock_shared() {
    lock_guard<mutex> lk(__mut_);
    unsigned readers = (__state_ & __n_readers_) - 1;
    __state_ &= ~__n_readers_;
    __state_ |= readers;
    if (__state_ & __write_entered_) {
        if (!readers)
            __gate2_.notify_one();
    } else if (readers == __n_readers_ - 1) {
        __gate1_.notify_one();
    }
}

_LIBCPP_END_NAMESPACE_STD
