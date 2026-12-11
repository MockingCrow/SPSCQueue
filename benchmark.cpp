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
  std::atomic<bool> consumerDone{false};
  std::atomic<bool> go{false};

  auto consumer_thread = std::thread([&] {
    pinThread(cpu1);
    consumerReady.store(true, std::memory_order_release);
    while (!go.load(std::memory_order_acquire)) {}

    consumer();
    consumerDone.store(true, std::memory_order_release);
  });


  pinThread(cpu2);
  while (!consumerReady.load(std::memory_order_acquire)) {}

  auto start = Clock::now();
  go.store(true, std::memory_order_release);
  producer();
  while (!consumerDone.load(std::memory_order_acquire)) {}
  auto finish = Clock::now();

  consumer_thread.join();
  return Nanoseconds(finish - start).count();
}


template<typename Producer, typename Consumer>
int64_t runThroughput(int cpu1, int cpu2, const int64_t iters, Producer&& producer, Consumer&& consumer) {
  auto run = [&] {
    constexpr int64_t prefill = 4096;
    for (int64_t i = 0; i < prefill; i++) {
      producer(i);
    }

    auto nano_count = 
      measure_work(
        cpu1, cpu2,
        [&] {
          for (int i = prefill; i < iters + prefill; i++) {
            producer(i);
          }
        },
        [&] {
          for (int i = 0; i < iters; i++) {
            consumer(i);
          }
        });

    for (int i = iters; i < iters + prefill; i++) {
      consumer(i);
    }
    return nano_count;
  };

  run();
  // run returns ns so to get Ops/s we divide ns by 10^9: iters / (ns / 10^9) == (iters * 10^9) / ns
  // to convert to Kops/s we divide Ops/s by 1000 (10^3): (iters * 10^9) / (ns * 10^3) == (iters * 10^6) / ns
  // We use Kops/s instead of Ops/s because iter * 10^9 may overflow int64_t if iters is at 10^10
  // we avoid doing (iters * 1000) / run() to calculate Mop/s directly because integer division would truncate decimal places
  return iters * 1'000'000 / run();
}

template<typename Producer, typename Consumer>
int64_t runRTT(int cpu1, int cpu2, int64_t iters, Producer&& producer, Consumer&& consumer) {
  auto run = [&] {
    return measure_work(
      cpu1, cpu2,
      [&] {
        for (int i = 0; i < iters; i++) {
          producer(i);
        }
      },
      [&] {
        for (int i = 0; i < iters; i++) {
          consumer();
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

static void printResults(std::vector<int64_t>& results, std::string unit, std::string label, double scale = 1.0, int precision = 0) {
  std::sort(results.begin(), results.end());
  std::cout << std::fixed << std::setprecision(precision) << label << ": " << "min=" << results.front() * scale << ", median=" 
    << results[results.size() / 2] * scale << ", max=" << results.back() * scale << " " << unit << "\n";
}

int main([[maybe_unused]] int argv, [[maybe_unused]] char* argc[]) {
  int cpu1 = 0;
  int cpu2 = 1;

  if (argv == 3) {
    cpu1 = std::stoi(argc[1]);
    cpu2 = std::stoi(argc[2]);
  }

  constexpr int64_t BOUNDED_ITERS = 50'000'000;
  constexpr int64_t UNBOUNDED_ITERS = 2'000'000;
  constexpr int64_t RTT_ITERS = 2'000'000;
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

  benchmarks.push_back({
    "rigtorp",
    [&](size_t capacity, int64_t iters) {
      rigtorp::SPSCQueue<int> q(capacity);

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
      rigtorp::SPSCQueue<int> q1(BOUNDED_CAPACITY);
      rigtorp::SPSCQueue<int> q2(BOUNDED_CAPACITY);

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
      auto pop = [&](rigtorp::SPSCQueue<int>& q, int expected) {
        int* p;
        while(!(p = q.front())) {}
        if (*p != expected) {
          throw std::runtime_error("cold test");
        }
        q.pop();
      };

      auto push = [&](rigtorp::SPSCQueue<int>& q, int value) {
        q.emplace(value);
      };
      return runCold(cpu1, cpu2, NUM_PAIRS, COLD_ROUNDS, 
                     []{return std::make_unique<rigtorp::SPSCQueue<int>>(8);},
                     pop, push);
    }
  });

  benchmarks.push_back({
    "mockingcrow (try_pop)",
    [&](size_t capacity, int64_t iters) {
      SPSCQueue<int> q(capacity);

      auto producer = [&](int64_t i) {
        q.emplace(static_cast<int>(i));
      };

      auto consumer = [&](int expected) {
        int val;
        while (!q.try_pop(val)) {}
        if (val != expected) {
          throw std::runtime_error("pop throughput");
        }
      };

      return runThroughput(cpu1, cpu2, iters, producer, consumer);
    },
    [&] {
      SPSCQueue<int> q1(BOUNDED_CAPACITY);
      SPSCQueue<int> q2(BOUNDED_CAPACITY);

      auto producer = [&](int64_t i) {
        q1.emplace(static_cast<int>(i));
        int val;
        while (!q2.try_pop(val)) {}
      };

      auto consumer = [&] {
        int val;
        while(!q1.try_pop(val)) {}
        q2.emplace(val);
      };

      return runRTT(cpu1, cpu2, RTT_ITERS, producer, consumer);
    },
    [&] {
      auto pop = [&](SPSCQueue<int>& q, int expected) {
        int val;
        while(!q.try_pop(val)) {}
        if (val != expected) {
          throw std::runtime_error("cold test");
        }
      };

      auto push = [&](SPSCQueue<int>& q, int value) {
        q.emplace(value);
      };
      return runCold(cpu1, cpu2, NUM_PAIRS, COLD_ROUNDS, 
                     []{return std::make_unique<SPSCQueue<int>>(8);},
                     pop, push);
    }
  });

  benchmarks.push_back({
    "rigtorp (try_pop)",
    [&](size_t capacity, int64_t iters) {
      rigtorp::SPSCQueue<int> q(capacity);

      auto producer = [&](int64_t i) {
        q.emplace(static_cast<int>(i));
      };

      auto consumer = [&](int64_t expected) {
        int val;
        while (!q.try_pop(val)) {}
        if (val != expected) {
          throw std::runtime_error("pop throughput");
        }
      };

      return runThroughput(cpu1, cpu2, iters, producer, consumer);
    },
    [&] {
      rigtorp::SPSCQueue<int> q1(BOUNDED_CAPACITY);
      rigtorp::SPSCQueue<int> q2(BOUNDED_CAPACITY);

      auto producer = [&](int64_t i) {
        q1.emplace(static_cast<int>(i));
        int val;
        while (!q2.try_pop(val)) {}
      };

      auto consumer = [&] {
        int val;
        while(!q1.try_pop(val)) {}
        q2.emplace(val);
      };

      return runRTT(cpu1, cpu2, RTT_ITERS, producer, consumer);
    },
    [&] {
      auto pop = [&](rigtorp::SPSCQueue<int>& q, int expected) {
        int val;
        while(!q.try_pop(val)) {}
        if (val != expected) {
          throw std::runtime_error("cold test");
        }
      };

      auto push = [&](rigtorp::SPSCQueue<int>& q, int value) {
        q.emplace(value);
      };
      return runCold(cpu1, cpu2, NUM_PAIRS, COLD_ROUNDS, 
                     []{return std::make_unique<rigtorp::SPSCQueue<int>>(8);},
                     pop, push);
    }
  });

  // Here odd counts up from 1 (1,2,3...), (i + 1) / 2 calculates the number of 2s that fit in the odd idx + 1
  // Even counts down from n - 1, n - (i / 2) calculates the number of 2s that fit then subtracts from n so idx=2 is n - 1 and idx=4 is n - 2
  // this creates an array with all unique step sizes (0, 1, 3, 2) +1 +2 +3 -- here 3 + 3 = 6 % 4 = 2
  const size_t n = benchmarks.size();
  std::vector<size_t> base_order(n);
  for (int i = 0; i < n; i++) {
    if (i == 0) {
      base_order[i] = 0;
    }
    else if (i % 2) {
      base_order[i] = (i + 1) / 2;
    }
    else {
      base_order[i] = n - (i / 2);
    }
  }

  for (size_t r = 0; r < n; r++) {
    for (size_t i = 0; i < n; i++) {
      size_t idx = (base_order[i] + r) % n;
      auto& benchmark = benchmarks[idx];
      benchmark.tpBoundedResults.push_back(benchmark.runTP(BOUNDED_CAPACITY, BOUNDED_ITERS));
      benchmark.tpUnboundedResults.push_back(benchmark.runTP(UNBOUNDED_CAPACITY, UNBOUNDED_ITERS));
      benchmark.rttResults.push_back(benchmark.runRTT());
      benchmark.coldResults.push_back(benchmark.runCold());
    }
  }

  for (auto& entry : benchmarks) {
    std::cout << entry.name << ": \n";
    printResults(entry.tpBoundedResults, "Mops/s", "  bounded", 1e-3, 1);
    printResults(entry.tpUnboundedResults, "Mops/s", "  unbounded", 1e-3, 1);
    printResults(entry.rttResults, "ns", "  rtt");
    printResults(entry.coldResults, "ns", "  cold");
    std::cout << "\n";
  }
}
