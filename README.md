The goal of this project was to get a practical understanding of concurrent ownership, memory ordering, optimization and benchmarking by building a single-producer, single-consumer (SPSC) ring buffer.

I started with a blind implementation of a SPSC ring buffer, then iteratively optimized and benchmarked, using [rigtorp's SPSCQueue](https://github.com/rigtorp/SPSCQueue) as a reference for a hyper optimized implementation. To keep the focus on my problem solving, I limited the amount I looked at rigtorp's version; first attempting my own optimization before comparing approaches.

## Naive Implementation
Implements basic SPSC circular queue functionality with no optimization. This was implemented blind without referencing rigtorp. It uses a monotonically increasing atomic `head` and `tail` that exclusively load with `memory_order_acquire` and store with `memory_order_release`. Slots are allocated upfront based on capacity. Capacity must be a power of 2 which allows us to avoid division and instead use `<head or tail> & capacity - 1` in place of modulo.

This differs from rigtorp's approach which allows for arbitrary capacity sizes and instead explicitly resets the index to zero when it reaches the end and uses an additional logical slot called "nextWriteIdx" to determine if a queue is empty of full.

## Version 1 Bugs
**Problem #1:** `try_pop` didn't call `std::destroy_at`. I thought this was fine because we can just overwrite the objects, but what I learned is that overwriting an object does not call its destructor. This is fine for ints, but if the element owns a resource this is a major problem.

[`QueueLifetimeTest`](https://github.com/MockingCrow/SPSCQueue/blob/main/UT/QueueTest.cpp#L77C1-L84C2) exposes this error when combined with valgrind. `Probe` intentionally has a move constructor that does not release the resources of the moved-from object, instead requiring the destructor to be called. Objects with swap-based move assignments, reusable scratch storage, etc. will all cause memory leaks if this bug is not fixed.

**Solution:** `try_pop` calls `std::destroy_at`

**Problem #2:** `try_push` doesn't construct in place, but rather assigns with `queue[idx] = item`. This only works if the slot contains a live object. The slot should never contain a live object when combined with the fix above.

A test like [`StringRoundTrip`](https://github.com/MockingCrow/SPSCQueue/blob/main/UT/QueueTest.cpp#L62-L75) exposes this bug and causes a `double free` error. After we `pop` and wrap around to again call `try_push`, the string assignment expects a live destination string and possibly interprets the leftover pointer as an exisiting buffer, then writes to *free memory*. When we wrap around again and call `destroy_at` we get the `double free` crash.

**Solution:** Construct in place rather than using assignment. Here we can just call `try_emplace` to invoke the copy/move constructors for that element. This means we should provide overloads for `lvalues` and `rvalues`.

## Benchmarking
I followed the benchmarking method used by rigtorp using `int` items:
**Bounded Throughput:** 50M operations on a 65,536 queue
**Unbounded Throughput:** 2M operations on a 2M-entry queue
**Warm Latency:** 2M round trips between 2 threads using 2 queues. This measure ping-pong hand-off latency with queue metadata already hot in CPU cache
**Cold Latency:** 262,144 queue pairs performing ping-pong hand-off over 4 rounds (1048576 operations). Measures performance when the queue state is not already in CPU cache.

```
--------------- MY QUEUE ---------------
MyQueue Bounded Throughput: 11.5348Mops/s
MyQueue Unbounded Throughput: 11.3155Mops/s
MyQueue Hot Latency: 281.149ns
MyQueue Cold Latency: 293.333ns
--------------- RIGTORP ---------------
Rigtorp Bounded Throughput: 39.0108Mops/s
Rigtorp Unbounded Throughput: 95.3157Mops/s
Rigtorp Hot Latency: 265.005ns
Rigtorp Cold Latency: 396.89ns
```

You can see from these results that my throughput is far far lower, particularly my unbounded throughput. The lack of a difference between my unbounded and bounded throughput indicates that there is some *other* bottleneck limiting my queue's performance.

I was suprised to see that my cold latency was better rigtorp's version. This is likely explained by my queue having a smaller memory footprint due to its more simplified implementation. This difference in footprint multiplied over 262,144 queue pairs would explain the significant difference in cold latency performance.

## Optimization
Use `memory_order_relaxed` when the consumer loads the head and the producer load the tail as those values are already ordered since only 1 thread owns those resources.
The performance gains from that change alone were not significant enough to be observed.
```
--------------- MY QUEUE ---------------
MyQueue Bounded Throughput: 11.1147 Mops/s
MyQueue Unbounded Throughput: 11.5795 Mops/s
MyQueue Hot Latency: 284.625ns
MyQueue Cold Latency: 283.569ns
```

Use `alignas(64)` to keep head and tail on different cache lines.
```
--------------- MY QUEUE ---------------
MyQueue Bounded Throughput: 12.2101 Mops/s
MyQueue Unbounded Throughput: 12.9439 Mops/s
MyQueue Hot Latency: 282.171ns
MyQueue Cold Latency: 335.99ns
```

Remove `fetch_add` and replace with `store`
```
--------------- MY QUEUE ---------------
MyQueue Bounded Throughput: 12.7314 Mops/s
MyQueue Unbounded Throughput: 13.0938 Mops/s
MyQueue Hot Latency: 290.988ns
MyQueue Cold Latency: 335.777ns
```

Create a local cache of the consumer's head on the producer side and vise versa; we only need to update the cache when the producer believes the queue is full or when the consumer believes the queue is empty. This create a **massive** improvement in my performance, and produces some very suprising results:
```
--------------- MY QUEUE ---------------
MyQueue Bounded Throughput: 54.9008 Mops/s
MyQueue Unbounded Throughput: 69.2457 Mops/s
MyQueue Hot Latency: 224.621ns
MyQueue Cold Latency: 333.692ns
--------------- RIGTORP ---------------
Rigtorp Bounded Throughput: 25.5347 Mops/s
Rigtorp Unbounded Throughput: 91.6466Mops/s
Rigtorp Hot Latency: 261.308ns
Rigtorp Cold Latency: 371.411ns
```

## Benchmark Investigation
All the above results left me with many questions:
Why is my bounded outperforming rigtorp's? Why are my bounded and unbounded Mops/s so close to each other?

These questions motivated me to take a second closer look at how I was benchmarking both queues, after which I identified a few problems:
1. Rigtorp doesn't use a power of 2 capacity -- by not testing with power of 2's, I was accidentally testing with different queue sizes between MyQueue and rigtorp's queue.
2. Rigtorp uses median instead of mean, which is more accurate to the normal speed of the queue.
3. My throughput and hot latency tests don't perform a warmup before testing
4. Threads are not pinned to a CPU - after consulting rigtorp's benchmarking code, I saw he uses `CPU_SET` to pin the thread to a specific CPU. This makes benchmarking more consistent by removing core migration which may affect cache data and increase variation in my tests.
5. The "finish" timestamp is taken after the threads `.join()` which includes the work involved in exiting the thread
6. My implementation of `push` uses `_mm_pause()` while rigtrop's version uses active spinning (not neccessarily a problem, but it does mean we were testing slightly different things) -- I'll move to active spinning.
7. My queue runs first every time, the order should alternate.

I made the following code changes while lightly referencing `rigtorp's` code:
1. Switch to active spinning
2. Use `std::construct_at` instead of placement new
3. BUG FIX: I was using `.allocate` and `.deallocate` like malloc - however those methods take an **element count** not a byte count so I changed `.allocate(sizeof(T) * capacity_)` -> `.allocate(capacity_)`

However, despite slight improvements I was still getting questionable results. I compared the performance of `rigtorp::SPSCQueue` with it's [published benchmarking results](https://github.com/rigtorp/SPSCQueue/blob/master/README.md#benchmarks) and realized that it was tremendously underperforming.
On an `AMD Ryzen 7 8745HS` the published benchmarks list a decoupled mops/s of `717.3` and a bounded mops/s of `219.3` -- meanwhile on my benchmark running on an `Intel Core Ultra 7 265H` (which is at *least* as good as the processor rigtorp used), I was getting a measly `~91.6` Mops/s unbounded and `~25.2` bounded from rigtorp's queue, meaning I was off by a factor of 10.

The problem ended up being the *optimization level* the executables were compiled with. When I rebuilt and retested using `-DCMAKE_BUILD_TYPE=Release` I got results much closer to what was officially listed. Additionally, this fixed the odd results I had been getting where rigtorp's `front()` + `pop()` path was massively underperforming.

**Bug:**
Running with optimization exposed a new bug when comparing the results from my benchmark with rigtorp's
When I run with rigtorp's [benchmark code](https://github.com/rigtorp/SPSCQueue/blob/master/src/SPSCQueueBenchmark.cpp) I get `Mops/s` in the range of 500 to 900
```
rigtorp:
  decoupled: min=566.6 median=588.6 max=662.5 Mops/s
  bounded  : min=467.5 median=591.3 max=900.5 Mops/s
rigtorp (try_pop):
  decoupled: min=221.5 median=243.2 max=370.9 Mops/s
  bounded  : min=346.5 median=529.2 max=574.9 Mops/s

mockingcrow:
  decoupled: min=824.1 median=897.4 max=897.4 Mops/s
  bounded  : min=823.3 median=824.5 max=824.5 Mops/s
mockingcrow (try_pop):
  decoupled: min=634.5 median=693.0 max=693.0 Mops/s
  bounded  : min=1118.4 median=1180.0 max=1180.0 Mops/s
```

When I ran with [my benchmark](https://github.com/MockingCrow/SPSCQueue/blob/main/benchmark.cpp) I got:
```
mockingcrow:
  bounded: min=1503.12, median=1534.68, max=1569.17 Mops/s
  unbounded: min=1139.36, median=1431.3, max=1560.38 Mops/s
mockingcrow (try_pop):
  bounded: min=259.679, median=622.614, max=694.893 Mops/s
  unbounded: min=258.569, median=460.418, max=735.703 Mops/s

rigtorp:
  bounded: min=227.497, median=368.979, max=562.216 Mops/s
  unbounded: min=181.391, median=353.104, max=565.807 Mops/s
rigtorp (try_pop):
  bounded: min=182.652, median=322.037, max=448.934 Mops/s
  unbounded: min=188.605, median=302.383, max=377.31 Mops/s
```
**Problem:** 
These results are clearly ridiculous - `1534.68 Mop/s` for a bounded throughput is unrealistic.

**Root Cause:**
With optimization enabled, the compiler is skipping work because I don't dereference the values I consume which causes the compiler to optimize away all the actual work.

**Fix:**
Actually dereference the values returned by `q.front()` and use it to check for correctness
```
- while (!q.front()) {}
-  q.pop();
-----------------------
+  int* p;
+  while (!(p = q.front())) {}
+  if (*p != expected) {
+    throw std::runtime_error("pop throughput");
+  }
+  q.pop();
```

After the fix my new results are as shown below.
This is a far more sane result. In fact it answered another question of mine: Why was my queue outperforming rigtorp's? I was well aware that the level of optimization I was currently was lower than rigtorp's and thus my queue should perform worse. After fixing the above bug you can see that rigtorp's performance **leaps** from 350-400 Mops/s to around 1000 Mops/s.
```
mockingcrow:
  bounded: min=954.37, median=971.106, max=1006.65 Mops/s
  unbounded: min=640.555, median=955.084, max=1206.11 Mops/s
  rtt: min=137.945, median=152.471, max=161.173 ns
  cold: min=175.375, median=180.899, max=187.7 ns

rigtorp:
  bounded: min=1084.92, median=1210.25, max=1281.52 Mops/s
  unbounded: min=499.01, median=1023.2, max=1264.47 Mops/s
  rtt: min=163.287, median=168.432, max=178.998 ns
  cold: min=226.967, median=228.692, max=232.352 ns

mockingcrow (try_pop):
  bounded: min=162.856, median=189.792, max=271.738 Mops/s
  unbounded: min=134.016, median=175.691, max=696.425 Mops/s

rigtorp (try_pop):
  bounded: min=102.309, median=136.222, max=158.605 Mops/s
  unbounded: min=102.614, median=123.886, max=217.249 Mops/s
```
We will also address the concernly slow performance of the `try_pop` path below.

The jump in `rigtorp's` performance is likely due to my changes slowing down the consumer thread, allowing the producer to run *ahead* of the consumer.

If the **consumer** runs ahead, it keeps the queue size near empty (~0-1 elements).
When the consumer and producer operate together on the same cache line, it causes cross-core L3 cache-line invalidations on almost every item.
1. The producer writes to `queue[0]` it marks that cache line as `Modified (M)` and all other core's copies as `Invalid (I)`
2. The consumer reads `queue[0],` but its copy is `Invalid` triggering a cache miss (pulls a fresh 64 bytes copy of the cache line), which then sets both core's copies to `Shared (S)` after the producer's core flushes that cache line to the L3 cache.
3. The producer writes to `queue[1]` which forces the producer's core to broadcast a `Read for Ownership (RFO)` to invalidate the consumer's copy and transition the producer's copy to `Modified`.
This sequence causes **16 cross-core invalidations per cache line**.

**Additionally** the above affect happens each time the consumer catches up to the producer and calls `tail_.load(std::memory_order_acquire)` -- this transitions the `tail_` cache line to `Shared`, meaning a call to `tail_.store(std::memory_order_release)` will require a `RFO` broadcast.

When the **producer** runs ahead:
1. Producer writes queue[0...15] (the whole 16 int 64 byte cache line) into its private L1 cache (`Modified` the whole time)
2. The consumer reads an earlier cache line that isn't being updated.
This sequence causes only 1 cross-core transfer per cache line.

These differences easily explain the 3x improvement

## Benchmarking Refactor
My benchmarking code is a mess and still has many reliablity flaws (such as both my and rigtorp's queue underperforming on the `try_pop` path), so I decided to refactor it based on `rigtorp's` implementation to see for myself what his code does better than mine.
- rigtorp's benchmark has designed around Separation of Concerns by decoupling the methods: `try_pop`, `pop`, `try_consume`, from the type of test: `throughput`, `hot latency`, `cold latency` and the type of Queue: `rigtorp::SPSCQueue`, `MyQueue`, `boost::lockfree::spsc_queue` which massively reduces redundent code, buggy behavior and excessively complexity.
- I also changed the formatting of my results to better improve readability
- Learned about Williams-design balanced latin squares.
```
Because baseOrder (0, 1, 3, 2) has unique step sizes (+1, +2, +3) between adjacent elements, shifting it modulo 4 spreads those 12 transitions across all 12 possible ordered pairs once each instead of repeating the same 4 pairs three times.
```

## Benchmark after refactor
```
mockingcrow:
  bounded: min=824.9, median=846.2, max=855.1 Mops/s
  unbounded: min=893.9, median=940.1, max=940.8 Mops/s
  rtt: min=170, median=177, max=183 ns
  cold: min=232, median=237, max=247 ns

rigtorp:
  bounded: min=628.4, median=718.1, max=810.5 Mops/s
  unbounded: min=591.8, median=610.0, max=661.3 Mops/s
  rtt: min=129, median=156, max=159 ns
  cold: min=218, median=224, max=226 ns

mockingcrow (try_pop):
  bounded: min=1384.5, median=1435.2, max=1435.3 Mops/s
  unbounded: min=557.0, median=821.6, max=921.8 Mops/s
  rtt: min=152, median=158, max=164 ns
  cold: min=218, median=226, max=227 ns

rigtorp (try_pop):
  bounded: min=324.4, median=399.4, max=419.4 Mops/s
  unbounded: min=168.0, median=229.3, max=273.0 Mops/s
  rtt: min=164, median=166, max=172 ns
  cold: min=223, median=227, max=230 ns
```

## More changes
Rigtorp's implementation also has `kFalseSharingRange=128`
Also has each thread keep a local cache of its own index for faster RTT

After 128 false sharing range:
```
mockingcrow:
  bounded: min=805.4, median=815.6, max=862.2 Mops/s
  unbounded: min=865.5, median=931.3, max=953.4 Mops/s
  rtt: min=157, median=178, max=179 ns
  cold: min=231, median=240, max=241 ns

rigtorp:
  bounded: min=675.9, median=742.4, max=843.8 Mops/s
  unbounded: min=576.8, median=593.8, max=608.0 Mops/s
  rtt: min=144, median=158, max=165 ns
  cold: min=220, median=236, max=241 ns

mockingcrow (try_pop):
  bounded: min=1315.1, median=1388.9, max=1521.2 Mops/s
  unbounded: min=680.1, median=700.5, max=887.2 Mops/s
  rtt: min=133, median=157, max=158 ns
  cold: min=217, median=224, max=226 ns

rigtorp (try_pop):
  bounded: min=259.8, median=338.5, max=393.6 Mops/s
  unbounded: min=126.7, median=239.1, max=255.5 Mops/s
  rtt: min=167, median=176, max=178 ns
  cold: min=226, median=240, max=245 ns
```

Remove empty check from pop() relying on expectation that front() has returned non-null before pop() is called
```
mockingcrow:
  bounded: min=944.4, median=973.7, max=979.3 Mops/s
  unbounded: min=591.4, median=730.2, max=782.0 Mops/s
  rtt: min=154, median=180, max=190 ns
  cold: min=222, median=229, max=233 ns
```
You can see the median jumped to `973.7`
