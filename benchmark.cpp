#include <chrono>
#include <cstdlib>
#include <iostream>
#include <ostream>
#include <pthread.h>
#include <sched.h>
#include <type_traits>
#include <random>
#include <ranges>
#include <thread>
#include <barrier>
#include <algorithm>

#include <rigtorp/SPSCQueue.h>
#include "SPSCQueue.h"

using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::duration<double, std::nano>;
using Microseconds = std::chrono::duration<double, std::micro>;
using Milliseconds = std::chrono::duration<double, std::milli>;
using Seconds = std::chrono::duration<double>;

void pinThread(int cpu) {
  if (cpu < 0) {
    return;
  }

  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);

  const int ret = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &set);
  if (ret) {
    std::cerr << "pthread_setaffinity_np error code: " << ret << "\n";
    std::exit(EXIT_FAILURE);
  }
}

template<typename WorkA, typename WorkB>
Nanoseconds measure_work(WorkA workA, WorkB workB) {
  Clock::time_point start{};
  Clock::time_point finish{};
  std::barrier start_barrier(2, [&]() {
    start = Clock::now();
  });
  std::barrier finish_barrier(2, [&]() {
    finish = Clock::now();
  });

  auto runner = [&](auto&& work, int cpu) {
    pinThread(cpu);
    work();
    start_barrier.arrive_and_wait();
    work();
    finish_barrier.arrive_and_wait();
  };

  std::thread threadA(runner, workA, 0);
  std::thread threadB(runner, workB, 1);

  threadA.join();
  threadB.join();

  return Nanoseconds(finish - start);
}

template<typename Queue>
double test_throughput_trypop(const size_t capacity, const uint64_t N) {
  Queue q(capacity);

  auto consumer = [&] {
    for (uint64_t i = 0; i < N; ++i) {
      int value;
      while (!q.try_pop(value)) {}
    }
  };

  auto producer = [&] {
    for (uint64_t i = 0; i < N; ++i) {
      q.push(i);
    }
  };

  const Nanoseconds elapsed = measure_work(consumer, producer);
  const double Mops_s = (static_cast<double>(N) / Seconds(elapsed).count()) / 1'000'000;

  return Mops_s;
}

template<typename Queue>
double test_throughput_pop(const size_t capacity, const uint64_t N) {
  Queue q(capacity);

  auto consumer = [&] {
    for (uint64_t i = 0; i < N; ++i) {
      while (!q.front()) {}
      q.pop();
    }
  };

  auto producer = [&] {
    for (uint64_t i = 0; i < N; ++i) {
      q.push(i);
    }
  };

  const Nanoseconds elapsed = measure_work(consumer, producer);
  const double Mops_s = (static_cast<double>(N) / Seconds(elapsed).count()) / 1'000'000;

  return Mops_s;
}

template<typename Queue>
Nanoseconds test_hot_latency(const size_t capacity, const uint64_t N) {
  Queue q1(capacity);
  Queue q2(capacity);

  auto consumer = [&]() {
    for (uint64_t i = 0; i < N; ++i) {
      q1.push(i);
      int temp;
      while (!q2.try_pop(temp)) {}
    }
  };

  auto producer = [&]() {
    for (uint64_t i = 0; i < N; ++i) {
      int temp;
      while(!q1.try_pop(temp)) {}
      q2.push(i);
    }
  };

  const Nanoseconds elapsed = measure_work(consumer, producer);
  return elapsed / static_cast<double>(N);
}

template<typename queue>
Nanoseconds test_cold_latency(size_t num_pairs = 262'144, size_t rounds = 4) {
  constexpr size_t capacity = 8;
  std::vector<std::unique_ptr<queue>> requests;
  std::vector<std::unique_ptr<queue>> responses;
  requests.reserve(num_pairs);
  responses.reserve(num_pairs);

  for (int i = 0; i < num_pairs; i++) {
    requests.push_back(std::make_unique<queue>(capacity));
    responses.push_back(std::make_unique<queue>(capacity));
  }

  auto requester = [&]() {
    for (int i = 0; i < rounds; i++) {
      for (int qidx = 0; qidx < num_pairs; qidx++) {
        int temp;
        (*requests[qidx]).push(qidx);
        while (!(*responses[qidx]).try_pop(temp)) {}
      }
    }
  };

  auto responder = [&]() {
    for (int i = 0; i < rounds; i++) {
      for (int qidx = 0; qidx < num_pairs; qidx++) {
        int temp;
        while (!(*requests[qidx]).try_pop(temp)) {}
        (*responses[qidx]).push(qidx);
      }
    }
  };

  const Nanoseconds elapsed = measure_work(requester, responder);
  return elapsed / static_cast<double>(num_pairs * rounds);
}

template<typename Unit>
struct Results {
  Unit median{};
  Unit minimum{};
  Unit maximum{};
};

template<typename Unit>
std::ostream& operator<<(std::ostream& os, const Results<Unit>& r) {
  os << "Median:" << r.median << " Minimum:" << r.minimum << " Maximum:" << r.maximum << "\n";
  return os;
}

template<typename Unit>
Results<Unit> summarize(std::vector<Unit> samples) {
  if (samples.empty()) {
    return {};
  }

  // Sort a copy, preserving the original trial order.
  std::sort(samples.begin(), samples.end());

  const size_t n = samples.size();

  const Unit median =
      n % 2 != 0
          ? samples[n / 2]
          : samples[n / 2 - 1] + (samples[n / 2] - samples[n / 2 - 1]) / 2.0;

  return {median, samples.front(), samples.back()};
}

template<typename TestA, typename TestB>
auto run(TestA testA, TestB testB, int num_trials) {
  using Unit = std::remove_cvref_t<decltype(testA())>;
  using OtherUnit = std::remove_cvref_t<decltype(testB())>;
  static_assert(
      std::is_same_v<Unit, OtherUnit>,
      "Both tests must return the same type");

  std::vector<Unit> a_trials(num_trials);
  std::vector<Unit> b_trials(num_trials);

  for (int i = 0; i < num_trials; i++) {
    if (i % 2) {
      a_trials[i] = testA();
      b_trials[i] = testB();
    }
    else {
      b_trials[i] = testB();
      a_trials[i] = testA();
    }
  }

  return std::pair{
      summarize(std::move(a_trials)),
      summarize(std::move(b_trials))
  };
}

int main() {
  constexpr uint64_t MANY = 1ULL << 26;
  constexpr uint64_t LESS = 1ULL << 21;
  constexpr int TRIALS = 10;
  constexpr int COLD_ROUNDS = 4;
  size_t queue_capacity = 1ULL << 16;
  size_t unbounded_queue_capacity = 1ULL << 21;


  auto my_bounded_throughput = [&]() { return test_throughput_pop<SPSCQueue<int>>(queue_capacity, MANY); };
  auto rig_bounded_throughput = [&]() { return test_throughput_pop<rigtorp::SPSCQueue<int>>(queue_capacity, MANY); };
  auto [my_throughput_res, rig_throughput_res] = run(my_bounded_throughput, rig_bounded_throughput, TRIALS);

  auto my_unbounded_throughput = [&]() { return test_throughput_pop<SPSCQueue<int>>(unbounded_queue_capacity, LESS); };
  auto rig_unbounded_throughput = [&]() { return test_throughput_pop<rigtorp::SPSCQueue<int>>(unbounded_queue_capacity, LESS); };
  auto [my_unbound_res, rig_unbound_res] = run(my_unbounded_throughput, rig_unbounded_throughput, TRIALS);

  auto my_bounded_throughput_trypop = [&]() { return test_throughput_trypop<SPSCQueue<int>>(queue_capacity, MANY); };
  auto rig_bounded_throughput_trypop = [&]() { return test_throughput_trypop<rigtorp::SPSCQueue<int>>(queue_capacity, MANY); };
  auto [my_throughput_trypop_res, rig_throughput_trypop_res] = run(my_bounded_throughput_trypop, rig_bounded_throughput_trypop, TRIALS);

  auto my_unbounded_throughput_trypop = [&]() { return test_throughput_trypop<SPSCQueue<int>>(unbounded_queue_capacity, LESS); };
  auto rig_unbounded_throughput_trypop = [&]() { return test_throughput_trypop<rigtorp::SPSCQueue<int>>(unbounded_queue_capacity, LESS); };
  auto [my_unbound_trypop_res, rig_unbound_trypop_res] = run(my_unbounded_throughput_trypop, rig_unbounded_throughput_trypop, TRIALS);

  auto my_hot = [&]() { return test_hot_latency<SPSCQueue<int>>(queue_capacity, LESS); };
  auto rig_hot = [&]() { return test_hot_latency<rigtorp::SPSCQueue<int>>(queue_capacity, LESS); };
  auto [my_hot_res, rig_hot_res] = run(my_hot, rig_hot, TRIALS);

  auto my_cold = [&]() { return test_cold_latency<SPSCQueue<int>>(queue_capacity, COLD_ROUNDS); };
  auto rig_cold = [&]() { return test_cold_latency<rigtorp::SPSCQueue<int>>(queue_capacity, COLD_ROUNDS); };
  auto [my_cold_res, rig_cold_res] = run(my_cold, rig_cold, TRIALS);

  std::cout << "MyQueue Bounded Throughput (Millions of Ops per Second): " << my_throughput_res;
  std::cout << "Rigtorp Bounded Throughput (Millions of Ops per Second): " << rig_throughput_res;
  std::cout << "\n";

  std::cout << "MyQueue Unbounded Throughput (Millions of Ops per Second): " << my_unbound_res;
  std::cout << "Rigtorp Unbounded Throughput (Millions of Ops per Second): " << rig_unbound_res;
  std::cout << "\n";

  std::cout << "(try_pop) MyQueue Bounded Throughput (Millions of Ops per Second): " << my_throughput_trypop_res;
  std::cout << "(try_pop) Rigtorp Bounded Throughput (Millions of Ops per Second): " << rig_throughput_trypop_res;
  std::cout << "\n";

  std::cout << "(try_pop) MyQueue Unbounded Throughput (Millions of Ops per Second): " << my_unbound_trypop_res;
  std::cout << "(try_pop) Rigtorp Unbounded Throughput (Millions of Ops per Second): " << rig_unbound_trypop_res;
  std::cout << "\n";

  std::cout << "MyQueue Hot Latency: " << my_hot_res;
  std::cout << "Rigtorp Hot Latency: " << rig_hot_res;
  std::cout << "\n";

  std::cout << "MyQueue Cold Latency: " << my_cold_res;
  std::cout << "Rigtorp Cold Latency: " << rig_cold_res;
  std::cout << "\n";
}
