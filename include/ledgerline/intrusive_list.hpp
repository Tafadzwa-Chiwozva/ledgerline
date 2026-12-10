#pragma once

#include <cstddef>
#include <iterator>
#include <type_traits>

namespace ledgerline {

template <typename T>
struct IntrusiveListNode {
    T* prev = nullptr;
    T* next = nullptr;

    [[nodiscard]] bool isLinked() const noexcept { return prev != nullptr || next != nullptr; }
};

template <typename T, IntrusiveListNode<T> T::*NodeMember>
class IntrusiveList {
public:
    class Iterator {
    public:
        using iterator_category = std::bidirectional_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = T*;
        using reference = T&;

        Iterator() noexcept = default;
        explicit Iterator(T* node) noexcept : current_(node) {}

        reference operator*() const noexcept { return *current_; }
        pointer operator->() const noexcept { return current_; }

        Iterator& operator++() noexcept {
            current_ = (current_->*NodeMember).next;
            return *this;
        }

        Iterator operator++(int) noexcept {
            Iterator tmp = *this;
            ++(*this);
            return tmp;
        }

        Iterator& operator--() noexcept {
            current_ = (current_->*NodeMember).prev;
            return *this;
        }

        Iterator operator--(int) noexcept {
            Iterator tmp = *this;
            --(*this);
            return tmp;
        }

        bool operator==(const Iterator& other) const noexcept { return current_ == other.current_; }
        bool operator!=(const Iterator& other) const noexcept { return current_ != other.current_; }

        [[nodiscard]] T* get() const noexcept { return current_; }

    private:
        T* current_ = nullptr;
    };

    using iterator = Iterator;
    using const_iterator = Iterator;

    IntrusiveList() noexcept = default;

    IntrusiveList(const IntrusiveList&) = delete;
    IntrusiveList& operator=(const IntrusiveList&) = delete;

    IntrusiveList(IntrusiveList&& other) noexcept
        : head_(other.head_), tail_(other.tail_), size_(other.size_) {
        other.head_ = nullptr;
        other.tail_ = nullptr;
        other.size_ = 0;
    }

    IntrusiveList& operator=(IntrusiveList&& other) noexcept {
        if (this != &other) {
            head_ = other.head_;
            tail_ = other.tail_;
            size_ = other.size_;
            other.head_ = nullptr;
            other.tail_ = nullptr;
            other.size_ = 0;
        }
        return *this;
    }

    void pushBack(T* node) noexcept {
        auto& nodeData = node->*NodeMember;
        nodeData.prev = tail_;
        nodeData.next = nullptr;

        if (tail_ != nullptr) {
            (tail_->*NodeMember).next = node;
        } else {
            head_ = node;
        }
        tail_ = node;
        ++size_;
    }

    void pushFront(T* node) noexcept {
        auto& nodeData = node->*NodeMember;
        nodeData.prev = nullptr;
        nodeData.next = head_;

        if (head_ != nullptr) {
            (head_->*NodeMember).prev = node;
        } else {
            tail_ = node;
        }
        head_ = node;
        ++size_;
    }

    void remove(T* node) noexcept {
        auto& nodeData = node->*NodeMember;

        if (nodeData.prev != nullptr) {
            (nodeData.prev->*NodeMember).next = nodeData.next;
        } else {
            head_ = nodeData.next;
        }

        if (nodeData.next != nullptr) {
            (nodeData.next->*NodeMember).prev = nodeData.prev;
        } else {
            tail_ = nodeData.prev;
        }

        nodeData.prev = nullptr;
        nodeData.next = nullptr;
        --size_;
    }

    [[nodiscard]] T* popFront() noexcept {
        if (head_ == nullptr)
            return nullptr;
        T* node = head_;
        remove(node);
        return node;
    }

    [[nodiscard]] T* popBack() noexcept {
        if (tail_ == nullptr)
            return nullptr;
        T* node = tail_;
        remove(node);
        return node;
    }

    [[nodiscard]] T* front() const noexcept { return head_; }
    [[nodiscard]] T* back() const noexcept { return tail_; }
    [[nodiscard]] bool empty() const noexcept { return head_ == nullptr; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    [[nodiscard]] iterator begin() noexcept { return iterator(head_); }
    [[nodiscard]] iterator end() noexcept { return iterator(nullptr); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(head_); }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(nullptr); }

    void clear() noexcept {
        while (head_ != nullptr) {
            T* next = (head_->*NodeMember).next;
            (head_->*NodeMember).prev = nullptr;
            (head_->*NodeMember).next = nullptr;
            head_ = next;
        }
        tail_ = nullptr;
        size_ = 0;
    }

private:
    T* head_ = nullptr;
    T* tail_ = nullptr;
    std::size_t size_ = 0;
};

}  // namespace ledgerline
