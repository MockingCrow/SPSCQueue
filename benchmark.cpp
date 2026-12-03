#include <chrono>
#include <iostream>
#include <thread>
#include <barrier>

#include <rigtorp/SPSCQueue.h>
#include "SPSCQueue.h"

using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::duration<double, std::nano>;
using Microseconds = std::chrono::duration<double, std::micro>;
using Milliseconds = std::chrono::duration<double, std::milli>;
using Seconds = std::chrono::duration<double>;

template<typename Queue>
double test_throughput(const size_t capacity, const uint64_t N) {
  Queue q(capacity);

  Clock::time_point start;
  std::barrier start_barrier(3, [&]() {
    start = Clock::now();
  });

  auto consumer = std::thread([&] {
    start_barrier.arrive_and_wait();

    for (uint64_t i = 0; i < N; ++i) {
      int value;
      while (!q.try_pop(value)) {}
    }
  });

  auto producer = std::thread([&] {
    start_barrier.arrive_and_wait();

    for (uint64_t i = 0; i < N; ++i) {
      q.push(i);
    }
  });

  start_barrier.arrive_and_wait();

  producer.join();
  consumer.join();

  auto end = Clock::now();
  auto totaltime = end - start;
  const double seconds = std::chrono::duration<double>(totaltime).count();
  const double Mops_s = (static_cast<double>(N) / seconds) / 1'000'000;

  return Mops_s;
}

template<typename Queue>
Nanoseconds test_hot_latency(const size_t capacity, const uint64_t N) {
  Queue q1(capacity);
  Queue q2(capacity);

  Clock::time_point start;
  std::barrier start_barrier(3, [&]() {
    start = Clock::now();
  });

  auto threadA = std::thread([&] {
    start_barrier.arrive_and_wait();

    for (uint64_t i = 0; i < N; ++i) {
      q1.push(i);
      int temp;
      while (!q2.try_pop(temp)) {}
    }
  });

  auto threadB = std::thread([&] {
    start_barrier.arrive_and_wait();

    for (uint64_t i = 0; i < N; ++i) {
      int temp;
      while(!q1.try_pop(temp)) {}
      q2.push(i);
    }
  });

  start_barrier.arrive_and_wait();

  threadA.join();
  threadB.join();

  auto end = Clock::now();
  return Nanoseconds(end - start) / static_cast<double>(N);
}

template<typename Queue>
Nanoseconds test_cold_latency(size_t num_pairs = 262'144, size_t rounds = 4) {
  constexpr size_t capacity = 8;
  std::vector<std::unique_ptr<Queue>> requests;
  std::vector<std::unique_ptr<Queue>> responses;
  requests.reserve(num_pairs);
  responses.reserve(num_pairs);

  for (int i = 0; i < num_pairs; i++) {
    requests.push_back(std::make_unique<Queue>(capacity));
    responses.push_back(std::make_unique<Queue>(capacity));
  }

  Clock::time_point start;
  std::barrier start_barrier(3, [&]() {
    start = Clock::now();
  });

  auto threadA = std::thread([&] {
    auto run = [&]() {
      for (int i = 0; i < rounds; i++) {
        for (int qidx = 0; qidx < num_pairs; qidx++) {
          int temp;
          (*requests[qidx]).push(qidx);
          while (!(*responses[qidx]).try_pop(temp)) {}
        }
      }
    };

    run();
    start_barrier.arrive_and_wait();
    run();
  });

  auto threadB = std::thread([&] {
    auto run = [&]() {
      for (int i = 0; i < rounds; i++) {
        for (int qidx = 0; qidx < num_pairs; qidx++) {
          int temp;
          while (!(*requests[qidx]).try_pop(temp)) {}
          (*responses[qidx]).push(qidx);
        }
      }
    };

    run();
    start_barrier.arrive_and_wait();
    run();
  });

  start_barrier.arrive_and_wait();

  threadA.join();
  threadB.join();

  auto end = Clock::now();
  return Nanoseconds(end - start) / (rounds * num_pairs);
}

int main() {
  constexpr uint64_t MANY = 50'000'000;
  constexpr uint64_t LESS = 2'000'000;
  size_t queue_capacity = 65'536;
  size_t unbounded_queue_capacity = 2'000'000;

  std::cout << "--------------- MY QUEUE ---------------\n";
  std::cout << "MyQueue Bounded Throughput: " << test_throughput<SPSCQueue<int>>(queue_capacity, MANY) << "Mops/s\n";
  std::cout << "MyQueue Unbounded Throughput: " << test_throughput<SPSCQueue<int>>(unbounded_queue_capacity, LESS) << "Mops/s\n";
  std::cout << "MyQueue Hot Latency: " << test_hot_latency<SPSCQueue<int>>(queue_capacity, LESS) << "\n";
  std::cout << "MyQueue Cold Latency: " << test_cold_latency<SPSCQueue<int>>(queue_capacity, 4) << "\n";

  std::cout << "--------------- RIGTORP ---------------\n";
  std::cout << "Rigtorp Bounded Throughput: " << test_throughput<rigtorp::SPSCQueue<int>>(queue_capacity, MANY) << "Mops/s\n";
  std::cout << "Rigtorp Unbounded Throughput: " << test_throughput<rigtorp::SPSCQueue<int>>(unbounded_queue_capacity, LESS) << "Mops/s\n";
  std::cout << "Rigtorp Hot Latency: " << test_hot_latency<rigtorp::SPSCQueue<int>>(queue_capacity, LESS) << "\n";
  std::cout << "Rigtorp Cold Latency: " << test_cold_latency<rigtorp::SPSCQueue<int>>(queue_capacity, 4) << "\n";
}
