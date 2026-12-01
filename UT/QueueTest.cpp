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

TEST_F(QueueTest, SingleThreadSanity) {
  ASSERT_EQ(q0.capacity(), 16);

  q0.try_push(Example(1, 2));
  ASSERT_EQ(q0.size(), 1);
  ASSERT_EQ(Example(1, 2), *q0.front());

  q0.try_emplace(3, 4);
  ASSERT_EQ(q0.size(), 2);
  ASSERT_EQ(Example(1, 2), *q0.front());

  q0.pop();
  ASSERT_EQ(q0.size(), 1);
 
  Example test;
  q0.try_pop(test);
  ASSERT_EQ(test, Example(3, 4));
}

TEST_F(QueueTest, ThreadedBase) {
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
