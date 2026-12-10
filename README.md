The goal of this project was to get a practical understanding of concurrent ownership, memory ordering, optimization and benchmarking by building a single-producer, single-consumer (SPSC) ring buffer.

I started with a blind implementation of a SPSC ring buffer, then iteratively optimized and benchmarked, using [rigtorp's SPSCQueue](https://github.com/rigtorp/SPSCQueue) as a reference for a hyper optimized implementation. To keep the focus on my problem solving, I limited the amount I looked at rigtorp's version; first attempting my own optimization before comparing approaches.

## Naive Implementation
Implements basic SPSC circular queue functionality with no optimization. This was implemented blind without referencing rigtorp. It uses a monotonically increasing atomic `head` and `tail` that exclusively load with `memory_order_acquire` and store with `memory_order_release`. Slots are allocated upfront based on capacity. Capacity must be a power of 2 which allows us to avoid division and instead use `<head or tail> & capacity - 1` in place of modulo.

This differs from rigtorp's approach which allows for arbitrary capacity sizes and instead explicitly resets the index to zero when it reaches the end and uses an additional logical slot called "nextWriteIdx" to determine if a queue is empty of full.

## Version 1 Bugs
1. **Problem:** `try_pop` didn't call `std::destroy_at`. I thought this was fine because we can just overwrite the objects, but what I learned is that overwriting an object does not call its destructor. This is fine for ints, but if the element owns a resource this is a major problem.

`QueueLifetimeTest` exposes this error when combined with valgrind. `Probe` intentionally has a move constructor that does not release the resources of the moved-from object, instead requiring the destructor to be called. Objects with swap-based move assignments, reusable scratch storage, etc. will all cause memory leaks if this bug is not fixed.

**Solution:** `try_pop` calls `std::destroy_at`

2. **Problem:** `try_push` doesn't construct in place, but rather assigns with `queue[idx] = item`. This only works if the slot contains a live object. The slot should never contain a live object when combined with the fix above.

A test like `StringRoundTrip` in `QueueTest.cpp` exposes this bug and causes a `double free` error. After we `pop` and wrap around to again call `try_push`, the string assignment expects a live destination string and possibly interprets the leftover pointer as an exisiting buffer, then writes to *free memory*. When we wrap around again and call `destroy_at` we get the `double free` crash.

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

Create a local cache of the consumer's head on the producer side and vise versa; we only need to update the cache when the producer believes the queue is full or when the consumer believes the queue is empty. This create a **massive** improvement in my performance, produce some very suprising results:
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
This odd benchmarking result motivated me to take a second closer look at how I was benchmarking both queues after which I identified a few problems:
1. Rigtorp doesn't use a power of 2 capacity -- by not testing with power of 2's, I was accidentally testing with different queue sizes between MyQueue and rigtorp's queue.
2. Rigtorp uses median instead of mean, which is more accurate to the normal speed of the queue.
2. My throughput and hot latency tests don't perform a warmup before testing
3. Threads are not pinned to a CPU - after consulting rigtorp's benchmarking code, I saw he uses `CPU_SET` to pin the thread to a specific CPU. This makes benchmarking more consistent by removing core migration which may affect cache data and increase variation in my tests.
4. The "finish" timestamp is taken after the threads `.join()` which includes the work involved in exiting the thread
5. My implementation of `push` uses `_mm_pause()` while rigtrop's version uses active spinning (not neccessarily a problem, but it does mean we were testing slightly different things) -- I'll move to active spinning.
6. My queue runs first every time, the order should alternate.

Code changes:
1. Switch to active spinning
2. Use `std::construct_at` instead of placement new
3. BUG: I was using `.allocate` and `.deallocate` like malloc - however those methods take an **element count** not a byte count so I changed `.allocate(sizeof(T) * capacity_)` -> `.allocate(capacity_)`


## New Benchmark
When looking at my benchmarking I compared the performance of `rigtorp::SPSCQueue` with it's [published benchmarking results](https://github.com/rigtorp/SPSCQueue/blob/master/README.md#benchmarks) and realized that it was tremendously underperforming.
The problem ended up being the optimization level the executables were compiled with. When I rebuilt and retested using `-DCMAKE_BUILD_TYPE=Release` I got results much closer to what was officially listed. Additionally, this fixed the odd results I had been getting where rigtorp's `front()` + `pop()` path was massively underperforming.

New Bug: Now that I enabled optimization, the compiler is skipping work because I don't dereference the values I consume which causes the compiler to optimize away all the actual work.
When I run with rigtorp's benchamrk code (showing only throughput as that is what is relevant);

RIGTORP
```
SPSCQueue:
  decoupled: min=566.6 median=588.6 max=662.5 Mops/s
  bounded  : min=467.5 median=591.3 max=900.5 Mops/s
SPSCQueue (try_pop):
  decoupled: min=221.5 median=243.2 max=370.9 Mops/s
  bounded  : min=346.5 median=529.2 max=574.9 Mops/s
SPSCQueue (try_consume):
  decoupled: min=247.5 median=464.6 max=510.7 Mops/s
  bounded  : min=704.3 median=725.1 max=889.6 Mops/s
```

MYQUEUE
```
SPSCQueue:
  decoupled: min=824.1 median=897.4 max=897.4 Mops/s
  bounded  : min=823.3 median=824.5 max=824.5 Mops/s
SPSCQueue (try_pop):
  decoupled: min=634.5 median=693.0 max=693.0 Mops/s
  bounded  : min=1118.4 median=1180.0 max=1180.0 Mops/s
```

When I run with min:
These results are clearly ridiculous - `1534.68 Mop/s` for a bounded throughput is unrealistic.
```
MyQueue Bounded Throughput (Millions of Ops per Second): Median:1534.68 Minimum:1503.12 Maximum:1569.17
Rigtorp Bounded Throughput (Millions of Ops per Second): Median:368.979 Minimum:227.497 Maximum:562.216

MyQueue Unbounded Throughput (Millions of Ops per Second): Median:1431.3 Minimum:1139.36 Maximum:1560.38
Rigtorp Unbounded Throughput (Millions of Ops per Second): Median:353.104 Minimum:181.391 Maximum:565.807

(try_pop) MyQueue Bounded Throughput (Millions of Ops per Second): Median:622.614 Minimum:259.679 Maximum:694.893
(try_pop) Rigtorp Bounded Throughput (Millions of Ops per Second): Median:322.037 Minimum:182.652 Maximum:448.934

(try_pop) MyQueue Unbounded Throughput (Millions of Ops per Second): Median:460.418 Minimum:258.569 Maximum:735.703
(try_pop) Rigtorp Unbounded Throughput (Millions of Ops per Second): Median:302.383 Minimum:188.605 Maximum:377.31
```

After fixing above issue my new benchmarks are:
```
MyQueue Bounded Throughput (Millions of Ops per Second): Median:971.106 Minimum:954.37 Maximum:1006.65
Rigtorp Bounded Throughput (Millions of Ops per Second): Median:1210.25 Minimum:1084.92 Maximum:1281.52

MyQueue Unbounded Throughput (Millions of Ops per Second): Median:955.084 Minimum:640.555 Maximum:1206.11
Rigtorp Unbounded Throughput (Millions of Ops per Second): Median:1023.2 Minimum:499.01 Maximum:1264.47

(try_pop) MyQueue Bounded Throughput (Millions of Ops per Second): Median:189.792 Minimum:162.856 Maximum:271.738
(try_pop) Rigtorp Bounded Throughput (Millions of Ops per Second): Median:136.222 Minimum:102.309 Maximum:158.605

(try_pop) MyQueue Unbounded Throughput (Millions of Ops per Second): Median:175.691 Minimum:134.016 Maximum:696.425
(try_pop) Rigtorp Unbounded Throughput (Millions of Ops per Second): Median:123.886 Minimum:102.614 Maximum:217.249

MyQueue Hot Latency: Median:152.471ns Minimum:137.945ns Maximum:161.173ns
Rigtorp Hot Latency: Median:168.432ns Minimum:163.287ns Maximum:178.998ns

MyQueue Cold Latency: Median:180.899ns Minimum:175.375ns Maximum:187.7ns
Rigtorp Cold Latency: Median:228.692ns Minimum:226.967ns Maximum:232.352ns
```
The suprising jump in `rigtorp's` performance from 350 - 450 Mops/s to over 1000 is likely due to my changes slowing down the consumer thread, allowing the producer to run ahead causing the queue to run **far** more efficiently.
If the consumer runs ahead of the producer, it keeps the queue size near empty (~0-1 elements).
When the consumer and producer operate together on the same cache line, it causes cross-core L3 cache-line invalidations on almost every item.
1. The producer writes to `queue[0]` it marks that cache line as `Modified (M)` and all other core's copies as `Invalid (I)`
2. The consumer reads `queue[0],` but its copy is `Invalid` triggering a cache miss (pulls a fresh 64 bytes copy of the cache line), which then sets both core's copies to `Shared (S)` after the producer's core flushes that cache line to the L3 cache.
3. The producer writes to `queue[1]` which forces the producer's core to broadcast a `Read for Ownership (RFO)` to invalidate the consumer's copy and transition the producer's copy to `Modified`.
This sequence causes **16 cross-core invalidations per cache line**.

**Additionally** the above affect happens each time the consumer catches up to the producer and calls `tail_.load(std::memory_order_acquire)` -- this transitions the `tail_` cache line to `Shared`, meaning a call to `tail_.store(std::memory_order_release)` will require a `RFO` broadcast.

When the producer runs ahead:
1. Producer writes queue[0...15] (the whole 16 int 64 byte cache line) into its private L1 cache (`Modified` the whole time)
2. The consumer reads an earlier cache line that isn't being updated.
This sequence causes only 1 cross-core transfer per cache line.

These differences easily explain the 3x improvement

**Big Benchmark changes**
My benchmarking code is a mess and still has many reliablity flaws, so I decided to refactor it based on `rigtorp's` implementation to see for myself what his code does better than mine.
- rigtorp's benchmark has designed around Separation of Concerns by decoupling the methods: `try_pop`, `pop`, `try_consume`, from the type of test: `throughput`, `hot latency`, `cold latency` and the type of Queue: `rigtorp::SPSCQueue`, `MyQueue`, `boost::lockfree::spsc_queue` which massively reduces redundent code, buggy behavior and excessively complexity.
- I also changed the formatting of my results to better improve readability
- Learned about Williams-design balanced latin squares.

## More changes
Rigtorp's implementation also has each thread keep a private copy of its **own** index as well as the buffer pointer and capacity.
