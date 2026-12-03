#include <stddef.h>
#include <memory>
#include <atomic>
#include <new>
#include <immintrin.h>

template<typename T, typename Allocator = std::allocator<T>>
class SPSCQueue {
public:
  explicit SPSCQueue(size_t capacity, const Allocator& allocator = Allocator()) : capacity_(capacity), allocator_(allocator) {
    if (capacity_ < 1) {
      capacity_ = 1;
    }

    if ((capacity_ & 1) == 1) {
      capacity_++;
    }

    idxMask = capacity_ - 1;

    queue = allocator_.allocate(sizeof(T) * capacity_);
  }

  ~SPSCQueue() {
    while(front()) {
      pop();
    }
    allocator_.deallocate(queue, sizeof(T) * capacity_);
  }

  SPSCQueue(SPSCQueue& other) = delete;
  SPSCQueue& operator=(SPSCQueue& right) = delete;

  bool try_push(const T& item) {
    return try_emplace(item);
  }

  bool try_push(T&& item) {
    return try_emplace(std::forward<T>(item));
  }

  void push(const T& item) {
    while (!try_emplace(item)) {
      _mm_pause();
    }
  }
 
  void push(T&& item) {
    while (!try_emplace(std::forward<T>(item))) {
      _mm_pause();
    }
  }

  template<typename... Args>
  bool try_emplace(Args&&... args) {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail - head == capacity_) {
      return false;
    }

    size_t idx = tail & idxMask;
    new (&queue[idx]) T(std::forward<Args>(args)...);
    tail_.fetch_add(1, std::memory_order_release);
    return true;
  }

  bool try_pop(T& out) {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail == head) {
      return false;
    }

    size_t idx = head & idxMask;

    out = std::move(queue[idx]);
    std::destroy_at(&queue[idx]);
    head_.fetch_add(1, std::memory_order_release);
    return true;
  }

  T* front() {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (head == tail) {
      return nullptr;
    }
    size_t idx = head & idxMask;

    return queue + (idx);
  }

  void pop() {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail == head) {
      return;
    }

    size_t idx = head & idxMask;

    std::destroy_at(&queue[idx]);
    head_.fetch_add(1, std::memory_order_release);
  }

  size_t size() { return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire); }

  bool empty() {
    return tail_.load(std::memory_order_acquire) == head_.load(std::memory_order_acquire);
  }

  size_t capacity() { return capacity_; }

private:
  size_t capacity_ = 0;
  std::atomic<size_t> head_ = 0;
  std::atomic<size_t> tail_ = 0;
  Allocator allocator_;

  T* queue = nullptr;

  size_t idxMask = 0;
};
