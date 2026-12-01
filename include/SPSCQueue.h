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
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail - head == capacity_) {
      return false;
    }

    queue[tail_ & idxMask] = item;
    tail_.store(tail + 1, std::memory_order_release);

    return true;
  }

  template<typename... Args>
  bool try_emplace(Args&&... args) {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail - head == capacity_) {
      return false;
    }
    new (&queue[tail]) T(std::forward<Args>(args)...);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  void push(const T& item) {
    while (!try_push(item)) {
      _mm_pause();
    }
  }

  bool try_pop(T& out) {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail == head) {
      return false;
    }

    out = std::move(queue[head & idxMask]);
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  T* front() {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (head == tail) {
      return nullptr;
    }

    return queue + (head & idxMask);
  }

  void pop() {
    size_t tail = tail_.load(std::memory_order_acquire);
    size_t head = head_.load(std::memory_order_acquire);
    if (tail == head) {
      return;
    }

    std::destroy_at(&queue[head]);
    head_.store(head + 1, std::memory_order_release);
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
