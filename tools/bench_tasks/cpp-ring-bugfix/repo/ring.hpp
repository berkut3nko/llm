#pragma once
#include <array>
#include <cstddef>
#include <stdexcept>

// Fixed-capacity FIFO queue. push() on a full buffer overwrites the oldest element.
template <typename T, std::size_t N>
class RingBuffer {
public:
    void push(const T& v) {
        data_[head_] = v;
        head_ = (head_ + 1) % N;
        if (count_ < N) ++count_;
    }

    // Removes and returns the oldest element. Throws std::out_of_range when empty.
    T pop() {
        if (count_ == 0) throw std::out_of_range("empty");
        std::size_t tail = (head_ + count_) % N;
        --count_;
        return data_[tail];
    }

    // Element i in age order: 0 is the oldest. Throws std::out_of_range when i >= size().
    const T& operator[](std::size_t i) const {
        if (i >= count_) throw std::out_of_range("index");
        return data_[(head_ + i) % N];
    }

    std::size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    bool full() const { return count_ == N; }

private:
    std::array<T, N> data_{};
    std::size_t head_ = 0;   // next write position
    std::size_t count_ = 0;
};
