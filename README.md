The goal of this project was to get a practical understanding of concurrent ownership, memory ordering, optimization and benchmarking by building a single-producer, single-consumer (SPSC) ring buffer.

I started with a blind implementation of a SPSC ring buffer, then iteratively optimized and benchmarked, using [rigtorp's SPSCQueue](https://github.com/rigtorp/SPSCQueue) as a reference for a hyper optimized implementation. To keep the focus on my problem solving, I limited the amount I looked at rigtorp's version; first attempting my own optimization before comparing approaches.

## Naive Implementation
Implements basic SPSC circular queue functionality with no optimization. This was implemented blind without referencing rigtorp. It uses a monotonically increasing atomic `head` and `tail` that exclusively load with `memory_order_acquire` and store with `memory_order_release`. Slots are allocated upfront based on capacity. Capacity must be a power of 2 which allows us to avoid division and instead use `<head or tail> & capacity - 1` in place of modulo.

## Version 1 Bugs
1. **Problem:** `try_pop` didn't call `std::destroy_at`. I thought this was fine because we can just overwrite the objects, but what I learned is that overwriting an object does not call its destructor. This is fine for ints, but if the element owns a resource this is a major problem.

`QueueLifetimeTest` exposes this error when combined with valgrind. `Probe` intentionally has a move constructor that does not release the resources of the moved-from object, instead requiring the destructor to be called. Objects with swap-based move assignments, reusable scratch storage, etc. will all cause memory leaks if this bug is not fixed.

**Solution:** `try_pop` calls `std::destroy_at`

2. **Problem:** `try_push` doesn't construct in place, but rather assigns with `queue[idx] = item`. This only works if the slot contains a live object. The slot should never contain a live object when combined with the fix above.

A test like `StringRoundTrip` in `QueueTest.cpp` exposes this bug and causes a `double free` error. After we `pop` and wrap around to again call `try_push`, the string assignment expects a live destination string and possibly interprets the leftover pointer as an exisiting buffer, then writes to *free memory*. When we wrap around again and call `destroy_at` we get the `double free` crash.

**Solution:** Construct in place rather than using assignment. Here we can just call `try_emplace` to invoke the copy/move constructors for that element. This means we should provide overloads for `lvalues` and `rvalues`.

## Benchmarking
### Throughput:
A producer thread pushes 100 million integers into the queue while the producer attempts to pop. I used `steady_clock` and `std::barrier` to make sure both threads start at the same time.

Throughput is measure with a producers and consumer thread both popping/pushing as fast as possible.
Latency is measured as a round trip between 2 threads with 2 queues (ping-pong handoff latency).
```
--------------- MY QUEUE ---------------
MyQueue Bounded Throughput: 11.2967Mops/s
MyQueue Unbounded Throughput: 11.4248Mops/s
MyQueue Hot Latency: 307.072ns
MyQueue Cold Latency: 287.896ns
--------------- RIGTORP ---------------
Rigtorp Bounded Throughput: 44.1893Mops/s
Rigtorp Unbounded Throughput: 95.9961Mops/s
Rigtorp Hot Latency: 264.978ns
Rigtorp Cold Latency: 398.26ns
```

You can see from these results that 
