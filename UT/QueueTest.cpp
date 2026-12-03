#include <gtest/gtest.h>
#include <thread>
#include "SPSCQueue.h"

struct Example {
  explicit Example() {}
  Example(int i, int j) : x(i), y(j) {}
  int x = 0;
  int y = 0;

  bool operator==(const Example&) const = default;
};

class QueueTest : public testing::Test {
protected:
  QueueTest() {}

  SPSCQueue<Example> q0{15};
};

struct Probe {
  std::unique_ptr<char[]> buffer;

  explicit Probe(int v = 0) : buffer(std::make_unique<char[]>(4096)) {}

  Probe(Probe&&) noexcept {};
  Probe& operator=(Probe&& other) noexcept {
    return *this;
  }

  ~Probe() = default; // The destructor should take care of the buffer
};

TEST_F(QueueTest, SingleThreadSanity) {
  ASSERT_EQ(q0.capacity(), 16);

  q0.try_push(Example(1, 2));
  ASSERT_EQ(q0.size(), 1);
  ASSERT_EQ(Example(1, 2), *q0.front());

  q0.try_push(Example(3, 4));
  ASSERT_EQ(q0.size(), 2);
  ASSERT_EQ(Example(1, 2), *q0.front());

  Example test;
  q0.try_pop(test);
  ASSERT_EQ(q0.size(), 1);
  ASSERT_EQ(test, Example(1, 2));
 
  q0.pop();
  ASSERT_EQ(q0.size(), 0);
  ASSERT_EQ(q0.front(), nullptr);

  Example test2;
  q0.try_emplace(5, 6);
  q0.try_emplace(7, 8);
  q0.try_pop(test2);
  ASSERT_EQ(test2, Example(5, 6));
  ASSERT_EQ(*q0.front(), Example(7, 8));
}

TEST_F(QueueTest, StringRoundTrip) {
  SPSCQueue<std::string> q(16);
  const std::string expected(4096, 'x');

  for (std::size_t i = 0; i < q.capacity() * 3; ++i) {
      ASSERT_TRUE(q.try_push(expected));

      const auto* actual = q.front();
      ASSERT_NE(actual, nullptr);
      ASSERT_EQ(*actual, expected);

      q.pop();
  }
}

TEST(QueueLifetimeTest, TryPopReleasesSourceResources) {
  SPSCQueue<Probe> q(16);
  Probe output;

  // This should cause a memory leak if destructor not called
  ASSERT_TRUE(q.try_emplace(42));
  ASSERT_TRUE(q.try_pop(output));
}

TEST_F(QueueTest, TryPop_Push) {
  constexpr int count = 100;
  SPSCQueue<int> q1(16);
  int sum = 0;
  auto consumer = std::thread([&] {
    for (int i = 0; i < count; ++i) {
      int value;
      while (!q1.try_pop(value)) {
        std::this_thread::yield();
      }
      sum += value;
    }
    std::cout << sum << '\n';
  });

  for (int i = 1; i <= count; ++i) {
    q1.push(i);
  }

  consumer.join();
  ASSERT_EQ(sum, 5050);
}

TEST_F(QueueTest, TryPop_TryEmplace) {
  constexpr int count = 100;
  SPSCQueue<int> q1(16);
  int sum = 0;
  auto consumer = std::thread([&] {
    for (int i = 0; i < count; ++i) {
      int value;
      while (!q1.try_pop(value)) {
        std::this_thread::yield();
      }
      sum += value;
    }
    std::cout << sum << '\n';
  });

  for (int i = 1; i <= count; ++i) {
    while (!q1.try_emplace(i)) {
      std::this_thread::yield();
    }
  }

  consumer.join();
  ASSERT_EQ(sum, 5050);
}

TEST_F(QueueTest, Pop_TryEmplace) {
  constexpr int count = 100;
  SPSCQueue<int> q1(16);
  int sum = 0;
  auto consumer = std::thread([&] {
    for (int i = 0; i < count; ++i) {
      int* elem;
      while ((elem = q1.front()) == nullptr) {
        std::this_thread::yield();
      }
      sum += *elem;
      q1.pop();
    }
    std::cout << sum << '\n';
  });

  for (int i = 1; i <= count; ++i) {
    while (!q1.try_emplace(i)) {
      std::this_thread::yield();
    }
  }

  consumer.join();
  ASSERT_EQ(sum, 5050);
}

TEST_F(QueueTest, Pop_Push) {
  constexpr int count = 100;
  SPSCQueue<int> q1(16);
  int sum = 0;
  auto consumer = std::thread([&] {
    for (int i = 0; i < count; ++i) {
      int* elem;
      while ((elem = q1.front()) == nullptr) {
        std::this_thread::yield();
      }
      sum += *elem;
      q1.pop();
    }
    std::cout << sum << '\n';
  });

  for (int i = 1; i <= count; ++i) {
    q1.push(i);
  }

  consumer.join();
  ASSERT_EQ(sum, 5050);
}
