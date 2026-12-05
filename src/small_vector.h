#pragma once

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <type_traits>
#include <vector>

// A vector of trivially copyable values whose first `N` elements live
// inside the object. For the short scratch lists hot paths build
// and drop by the million — a lookup's name path, a rule's candidate
// window — where `std::vector` paid one heap allocation (and one free)
// per list. Element order, contents and every operation's effect are
// those of `std::vector`; only where the elements live differs, and a
// list longer than `N` moves to the heap like a vector would.
template <class T, std::size_t N>
class SmallVec {
    static_assert(std::is_trivially_copyable<T>::value,
                  "SmallVec holds trivially copyable values only");
    static_assert(std::is_default_constructible<T>::value,
                  "SmallVec's inline slots are default-constructed");
    static_assert(N > 0, "SmallVec needs inline room");

public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T*;
    using const_iterator = const T*;
    using reference = T&;
    using const_reference = const T&;

    SmallVec() noexcept {}
    SmallVec(std::initializer_list<T> il) { assign(il.begin(), il.end()); }
    template <class It>
    SmallVec(It first, It last) { assign(first, last); }
    explicit SmallVec(const std::vector<T>& v) { assign(v.begin(), v.end()); }
    SmallVec(const SmallVec& o) { assign(o.begin(), o.end()); }
    SmallVec& operator=(const SmallVec& o) {
        if (this != &o) assign(o.begin(), o.end());
        return *this;
    }
    SmallVec(SmallVec&& o) noexcept { steal(o); }
    SmallVec& operator=(SmallVec&& o) noexcept {
        if (this != &o) {
            release();
            steal(o);
        }
        return *this;
    }
    SmallVec& operator=(std::initializer_list<T> il) {
        assign(il.begin(), il.end());
        return *this;
    }
    SmallVec& operator=(const std::vector<T>& v) {
        assign(v.begin(), v.end());
        return *this;
    }
    ~SmallVec() { release(); }

    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    T* data() noexcept { return heap_ ? heap_ : inl_; }
    const T* data() const noexcept { return heap_ ? heap_ : inl_; }
    iterator begin() noexcept { return data(); }
    iterator end() noexcept { return data() + size_; }
    const_iterator begin() const noexcept { return data(); }
    const_iterator end() const noexcept { return data() + size_; }
    const_iterator cbegin() const noexcept { return data(); }
    const_iterator cend() const noexcept { return data() + size_; }
    std::reverse_iterator<iterator> rbegin() noexcept { return std::reverse_iterator<iterator>(end()); }
    std::reverse_iterator<iterator> rend() noexcept { return std::reverse_iterator<iterator>(begin()); }
    std::reverse_iterator<const_iterator> rbegin() const noexcept { return std::reverse_iterator<const_iterator>(end()); }
    std::reverse_iterator<const_iterator> rend() const noexcept { return std::reverse_iterator<const_iterator>(begin()); }
    T& operator[](std::size_t i) noexcept { return data()[i]; }
    const T& operator[](std::size_t i) const noexcept { return data()[i]; }
    T& front() noexcept { return data()[0]; }
    const T& front() const noexcept { return data()[0]; }
    T& back() noexcept { return data()[size_ - 1]; }
    const T& back() const noexcept { return data()[size_ - 1]; }

    void reserve(std::size_t n) { if (n > cap_) grow_to(n); }
    void clear() noexcept { size_ = 0; }
    void push_back(const T& v) {
        if (size_ == cap_) {
            const T copy = v;   // `v` may live in this buffer
            grow_to(cap_ * 2);
            data()[size_++] = copy;
            return;
        }
        data()[size_++] = v;
    }
    template <class... A>
    T& emplace_back(A&&... a) {
        push_back(T(static_cast<A&&>(a)...));
        return back();
    }
    void pop_back() noexcept { --size_; }
    void resize(std::size_t n) {
        if (n > size_) {
            reserve(n);
            for (std::size_t i = size_; i < n; ++i) data()[i] = T();
        }
        size_ = n;
    }
    template <class It>
    void assign(It first, It last) {
        size_ = 0;
        for (; first != last; ++first) push_back(*first);
    }
    iterator erase(const_iterator first, const_iterator last) {
        T* d = data();
        const std::size_t s = static_cast<std::size_t>(first - d);
        const std::size_t e = static_cast<std::size_t>(last - d);
        std::copy(d + e, d + size_, d + s);
        size_ -= e - s;
        return d + s;
    }
    iterator erase(const_iterator pos) { return erase(pos, pos + 1); }
    iterator insert(const_iterator pos, const T& v) {
        const std::size_t idx = static_cast<std::size_t>(pos - data());
        const T copy = v;
        if (size_ == cap_) grow_to(cap_ * 2);
        T* d = data();
        std::copy_backward(d + idx, d + size_, d + size_ + 1);
        d[idx] = copy;
        ++size_;
        return d + idx;
    }
    std::vector<T> to_vector() const { return std::vector<T>(begin(), end()); }

    friend bool operator==(const SmallVec& a, const SmallVec& b) {
        if (a.size_ != b.size_) return false;
        for (std::size_t i = 0; i < a.size_; ++i)
            if (!(a[i] == b[i])) return false;
        return true;
    }
    friend bool operator!=(const SmallVec& a, const SmallVec& b) { return !(a == b); }

private:
    void grow_to(std::size_t n) {
        T* fresh = new T[n];
        std::copy(data(), data() + size_, fresh);
        release();
        heap_ = fresh;
        cap_ = n;
    }
    void release() noexcept {
        delete[] heap_;
        heap_ = nullptr;
        cap_ = N;
    }
    void steal(SmallVec& o) noexcept {
        size_ = o.size_;
        if (o.heap_) {
            heap_ = o.heap_;
            cap_ = o.cap_;
            o.heap_ = nullptr;
            o.cap_ = N;
        } else {
            std::copy(o.inl_, o.inl_ + size_, inl_);
        }
        o.size_ = 0;
    }
    T inl_[N] = {};
    T* heap_ = nullptr;
    std::size_t size_ = 0;
    std::size_t cap_ = N;
};
