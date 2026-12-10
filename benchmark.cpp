#include <atomic>
#include <functional>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <ostream>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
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

template<typename Producer, typename Consumer>
int64_t measure_work(int cpu1, int cpu2, Producer&& producer, Consumer&& consumer) {
  std::atomic<bool> consumerReady{false};
  std::atomic<bool> go{false};

  auto consumer_thread = std::thread([&] {
    pinThread(cpu1);
    consumerReady.store(true, std::memory_order_release);
    while (!go.load(std::memory_order_acquire)) {}

    consumer();
  });


  pinThread(cpu2);
  while (!consumerReady.load(std::memory_order_acquire)) {}

  auto start = Clock::now();
  go.store(true, std::memory_order_release);
  producer();

  consumer_thread.join();
  auto finish = Clock::now();
  return Nanoseconds(finish - start).count();
}


template<typename Producer, typename Consumer>
int64_t runThroughput(int cpu1, int cpu2, const int iters, Producer&& producer, Consumer&& consumer) {
  auto run = [&] {
    constexpr int64_t prefill = 4096;
    for (int64_t i = 0; i < prefill; i++) {
      producer(i);
    }

    auto nano_count = 
      measure_work(
        cpu1, cpu2,
        [&] {
          for (int i = 0; i < iters; i++) {
            consumer(i);
          }
        },
        [&] {
          for (int i = prefill; i < iters + prefill; i++) {
            producer(i);
          }
        });

    for (int i = iters; i < iters + prefill; i++) {
      consumer(i);
    }
    return nano_count;
  };

  run();
  return iters / run() / 1'000'000;
}

template<typename Producer, typename Consumer>
int64_t runRTT(int cpu1, int cpu2, int64_t iters, Producer&& producer, Consumer&& consumer) {
  auto run = [&] {
    return measure_work(
      cpu1, cpu2,
      [&] {
        for (int i = 0; i < iters; i++) {
          consumer();
        }
      },
      [&] {
        for (int i = 0; i < iters; i++) {
          producer(i);
        }
      }
    );
  };

  run();
  return run() / iters;
}

template<typename MakeQ, typename Pop, typename Push>
int64_t runCold(int cpu1, int cpu2, size_t num_pairs, int64_t rounds, MakeQ&& makeQ, Pop&& pop, Push&& push) {
  std::vector<decltype(makeQ())> q_list1;
  std::vector<decltype(makeQ())> q_list2;

  q_list1.reserve(num_pairs);
  q_list2.reserve(num_pairs);
  for (size_t i = 0; i < num_pairs; i++) {
    q_list1.emplace_back(makeQ());
    q_list2.emplace_back(makeQ());
  }

  auto run = [&] {
    return measure_work(cpu1, cpu2,
    [&] {
      for (int r = 0; r < rounds; r++) {
        for (int i = 0; i < num_pairs; i++) {
          push(*q_list1[i], static_cast<int>(i));
          pop(*q_list2[i], static_cast<int>(i));
        }
      }
    },
    [&] {
      for (int r = 0; r < rounds; r++) {
        for (size_t i = 0; i < num_pairs; i++) {
          pop(*q_list1[i], static_cast<int>(i));
          push(*q_list2[i], static_cast<int>(i));
        }
      }
    }
    );
  };

  run();
  return run() / (num_pairs * rounds);
}

struct BenchEntry {
  std::string name;
  std::function<int64_t(size_t, int64_t)> runTP;
  std::function<int64_t()> runRTT;
  std::function<int64_t()> runCold;
  std::vector<int64_t> tpBoundedResults;
  std::vector<int64_t> tpUnboundedResults;
  std::vector<int64_t> rttResults;
  std::vector<int64_t> coldResults;
};

static void printResults(BenchEntry& entry, int scale, int precision) {
  std::cout << entry.name << "\n";
  std::sort(entry.tpBoundedResults.begin(), entry.tpBoundedResults.end());
  std::sort(entry.tpUnboundedResults.begin(), entry.tpUnboundedResults.end());
  std::sort(entry.rttResults.begin(), entry.rttResults.end());
  std::sort(entry.coldResults.begin(), entry.coldResults.end());

  std::vector<int64_t>& res = entry.tpBoundedResults;
  std::cout << std::setprecision(precision) << "bounded: " << "min=" << res.front() * scale << ", median=" 
    << res[res.size() / 2] * scale << ", max=" << res.back() * scale << "\n";

  res = entry.tpUnboundedResults;
  std::cout << std::setprecision(precision) << "unbounded: " << "min=" << res.front() * scale << ", median=" 
    << res[res.size() / 2] * scale << ", max=" << res.back() * scale << "\n";

  res = entry.rttResults;
  std::cout << std::setprecision(precision) << "hot latency: " << "min=" << res.front() * scale << ", median=" 
    << res[res.size() / 2] * scale << ", max=" << res.back() * scale << "\n";

  res = entry.coldResults;
  std::cout << std::setprecision(precision) << "cold latency: " << "min=" << res.front() * scale << ", median=" 
    << res[res.size() / 2] * scale << ", max=" << res.back() * scale << "\n";
}

int main([[maybe_unused]] int argv, [[maybe_unused]] char* argc[]) {
  int cpu1 = 0;
  int cpu2 = 1;

  if (argv == 3) {
    cpu1 = std::stoi(argc[1]);
    cpu2 = std::stoi(argc[2]);
  }

  constexpr uint64_t BOUNDED_ITERS = 50'000'000;
  constexpr uint64_t UNBOUNDED_ITERS = 2'000'000;
  constexpr uint64_t RTT_ITERS = 2'000'000;
  constexpr int COLD_ROUNDS = 4;
  constexpr size_t NUM_PAIRS = 262144;
  size_t BOUNDED_CAPACITY = 1ULL << 16;
  size_t UNBOUNDED_CAPACITY = 1ULL << 21;

  std::vector<BenchEntry> benchmarks;

  benchmarks.push_back({
    "mockingcrow",
    [&](size_t capacity, int64_t iters) {
      SPSCQueue<int> q(capacity);

      auto producer = [&](int64_t i) {
        q.emplace(static_cast<int>(i));
      };

      auto consumer = [&](int expected) {
        int* p;
        while (!(p = q.front())) {}
        if (*p != expected) {
          throw std::runtime_error("pop throughput");
        }
        q.pop();
      };

      return runThroughput(cpu1, cpu2, iters, producer, consumer);
    },
    [&] {
      SPSCQueue<int> q1(BOUNDED_CAPACITY);
      SPSCQueue<int> q2(BOUNDED_CAPACITY);

      auto producer = [&](int64_t i) {
        q1.emplace(i);
        while (!q2.front()) {}
        q2.pop();
      };

      auto consumer = [&] {
        int* p;
        while(!(p = q1.front())) {}
        q2.emplace(*p);
        q1.pop();
      };

      return runRTT(cpu1, cpu2, RTT_ITERS, producer, consumer);
    },
    [&] {
      auto pop = [&](SPSCQueue<int>& q, int expected) {
        int* p;
        while(!(p = q.front())) {}
        if (*p != expected) {
          throw std::runtime_error("cold test");
        }
        q.pop();
      };

      auto push = [&](SPSCQueue<int>& q, int value) {
        q.emplace(value);
      };
      return runCold(cpu1, cpu2, NUM_PAIRS, COLD_ROUNDS, 
                     []{return std::make_unique<SPSCQueue<int>>(8);},
                     pop, push);
    }
  });

  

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

