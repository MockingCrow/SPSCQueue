#include <bit>
#include <stddef.h>
#include <memory>
#include <atomic>
#include <limits>
#include <immintrin.h>
#include <stdexcept>

template<typename T, typename Allocator = std::allocator<T>>
class SPSCQueue {
public:
  explicit SPSCQueue(size_t capacity, const Allocator& allocator = Allocator()) : capacity_(capacity), allocator_(allocator) {
    if (capacity_ < 1) {
      capacity_ = 1;
    }

    constexpr size_t maxValidCapacity = size_t{1} << (std::numeric_limits<size_t>::digits - 1);
    if (capacity_ > maxValidCapacity) {
      throw std::length_error("Requested capacity of queue is larger than supported");
    }

    capacity_ = std::bit_ceil(capacity_);

    idxMask = capacity_ - 1;
    queue = allocator_.allocate(capacity_);
  }

  ~SPSCQueue() {
    while(front()) {
      pop();
    }
    allocator_.deallocate(queue, capacity_);
  }

  SPSCQueue(const SPSCQueue& other) = delete;
  SPSCQueue& operator=(const SPSCQueue& right) = delete;

  bool try_push(const T& item) {
    return try_emplace(item);
  }

  bool try_push(T&& item) {
    return try_emplace(std::forward<T>(item));
  }

  void push(const T& item) {
    emplace(item);
  }
 
  void push(T&& item) {
    emplace(std::forward<T>(item));
  }

  template<typename... Args>
  bool emplace(Args&&... args) {
    size_t tail = tail_.load(std::memory_order_relaxed);
    size_t head = producer.head_cache;
    while (tail - head == capacity_) {
      head = head_.load(std::memory_order_acquire);
      producer.head_cache = head;
    }

    size_t idx = tail & idxMask;
    std::construct_at(&queue[idx], std::forward<Args>(args)...);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  template<typename... Args>
  bool try_emplace(Args&&... args) {
    size_t tail = tail_.load(std::memory_order_relaxed);
    size_t head = producer.head_cache;
    if (tail - head == capacity_) {
      head = head_.load(std::memory_order_acquire);
      producer.head_cache = head;
      if (tail - head == capacity_) {
        return false;
      }
    }

    size_t idx = tail & idxMask;
    std::construct_at(&queue[idx], std::forward<Args>(args)...);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  bool try_pop(T& out) {
    size_t head = head_.load(std::memory_order_relaxed);
    size_t tail = consumer.tail_cache;
    if (tail == head) {
      tail = tail_.load(std::memory_order_acquire);
      consumer.tail_cache = tail;
      if (tail == head) {
        return false;
      }
    }

    size_t idx = head & idxMask;

    out = std::move(queue[idx]);
    std::destroy_at(&queue[idx]);
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  T* front() {
    size_t head = head_.load(std::memory_order_relaxed);
    size_t tail = consumer.tail_cache;
    if (head == tail) {
      tail = tail_.load(std::memory_order_acquire);
      consumer.tail_cache = tail;
      if (head == tail) {
        return nullptr;
      }
    }

    size_t idx = head & idxMask;

    return queue + (idx);
  }

  // we rely on the precondition that front() has been called
  void pop() {
    size_t head = head_.load(std::memory_order_relaxed);
    size_t tail = consumer.tail_cache;

    size_t idx = head & idxMask;

    std::destroy_at(&queue[idx]);
    head_.store(head + 1, std::memory_order_release);
  }

  size_t size() { return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire); }

  bool empty() {
    return tail_.load(std::memory_order_acquire) == head_.load(std::memory_order_acquire);
  }

  size_t capacity() { return capacity_; }

private:
  size_t capacity_ = 0;
  Allocator allocator_;
  T* queue = nullptr;
  size_t idxMask = 0;
  static constexpr size_t kFalseSharingRange = 128;

  struct alignas(kFalseSharingRange) Producer {
    //size_t tail = 0;
    size_t head_cache = 0;
    //size_t capacity = 0;
    //T* queue = nullptr;
  };

  struct alignas(kFalseSharingRange) Consumer {
    size_t tail_cache = 0;
  };

  Producer producer;
  Consumer consumer;
  alignas(kFalseSharingRange) std::atomic<size_t> head_ = 0;
  alignas(kFalseSharingRange) std::atomic<size_t> tail_ = 0;
};
