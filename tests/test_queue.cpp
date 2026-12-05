#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <memory>
#include <numeric>
#include <thread>
#include <utility>
#include <vector>

#include "queue.hpp"

using namespace prlll;

struct MoveOnlyPayload {
  static constexpr size_t WORDS = 64;
  inline static std::atomic<int64_t> live{0};

  int id = -1;
  std::unique_ptr<uint64_t[]> buf;

  MoveOnlyPayload() { live.fetch_add(1, std::memory_order_relaxed); }

  explicit MoveOnlyPayload(int k)
      : id(k), buf(std::make_unique<uint64_t[]>(WORDS)) {
    live.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < WORDS; ++i) {
      buf[i] = (static_cast<uint64_t>(k) << 32) ^ (i + 0x9e3779b97f4a7c15ULL);
    }
  }

  ~MoveOnlyPayload() { live.fetch_sub(1, std::memory_order_relaxed); }

  MoveOnlyPayload(MoveOnlyPayload const &) = delete;
  MoveOnlyPayload &operator=(MoveOnlyPayload const &) = delete;

  MoveOnlyPayload(MoveOnlyPayload &&o) noexcept
      : id(std::exchange(o.id, -1)), buf(std::move(o.buf)) {
    live.fetch_add(1, std::memory_order_relaxed);
  }

  MoveOnlyPayload &operator=(MoveOnlyPayload &&o) noexcept {
    if (this != &o) {
      id = std::exchange(o.id, -1);
      buf = std::move(o.buf);
    }
    return *this;
  }

  bool valid() const {
    if (id < 0 || !buf) {
      return false;
    }
    for (size_t i = 0; i < WORDS; ++i) {
      uint64_t expected =
          (static_cast<uint64_t>(id) << 32) ^ (i + 0x9e3779b97f4a7c15ULL);
      if (buf[i] != expected) {
        return false;
      }
    }
    return true;
  }
};

// 1. Single-thread: empty pop, batch FIFO, 0 <-> 1 stepping, non-empty dtor
void test_sequential() {
  {
    Queue<int> q;

    int out = 42;
    bool ok = q.try_pop(out);
    assert(!ok && out == 42);

    constexpr size_t N = 32;
    std::vector<int> inputs(N);
    std::iota(inputs.begin(), inputs.end(), 0);
    for (int x : inputs) {
      q.push(int(x));
    }

    std::vector<int> outputs(N, -1);
    for (size_t i = 0; i < N; ++i) {
      bool popped = q.try_pop(outputs[i]);
      assert(popped);
    }
    assert(outputs == inputs);

    ok = q.try_pop(out);
    assert(!ok && out == 42);

    for (int i = 0; i < 32; ++i) {
      q.push(int(i));
      int v = -1;
      bool popped = q.try_pop(v);
      assert(popped && v == i);
      bool extra = q.try_pop(v);
      assert(!extra && v == i);
    }
  }

  assert(MoveOnlyPayload::live.load(std::memory_order_relaxed) == 0);
  {
    Queue<MoveOnlyPayload> leftover;
    for (int i = 0; i < 16; ++i) {
      leftover.push(MoveOnlyPayload(i));
    }
    MoveOnlyPayload first;
    bool ok = leftover.try_pop(first);
    assert(ok && first.id == 0 && first.valid());
  }
  assert(MoveOnlyPayload::live.load(std::memory_order_relaxed) == 0);
}

void run_mpmc_fifo(int prods, int cons, int per_prod, int prod_yield_stride) {
  Queue<int> q;
  int total = prods * per_prod;

  std::latch start(prods + cons);
  std::atomic<int> remaining{total};

  std::vector<std::thread> producers;
  for (int p = 0; p < prods; ++p) {
    producers.emplace_back([&, p]() {
      start.arrive_and_wait();
      int base = p * per_prod;
      for (int seq = 0; seq < per_prod; ++seq) {
        q.push(int(base + seq));
        if (prod_yield_stride > 0 && (seq % prod_yield_stride) == 0) {
          std::this_thread::yield();
        }
      }
    });
  }

  std::vector<std::vector<int>> logs(cons);
  std::vector<std::thread> consumers;
  for (int c = 0; c < cons; ++c) {
    consumers.emplace_back([&, c]() {
      start.arrive_and_wait();
      std::vector<int> last_seq(prods, -1);
      while (remaining.load(std::memory_order_relaxed) > 0) {
        int val = -1;
        bool ok = q.try_pop(val);
        if (ok) {
          int p = val / per_prod;
          int seq = val % per_prod;
          assert(p >= 0 && p < prods);
          assert(seq > last_seq[p]);
          last_seq[p] = seq;
          logs[c].push_back(val);
          remaining.fetch_sub(1, std::memory_order_relaxed);
        } else {
          assert(val == -1);
          std::this_thread::yield();
        }
      }
    });
  }

  for (auto &t : producers) {
    t.join();
  }
  for (auto &t : consumers) {
    t.join();
  }

  int extra = -1;
  bool has_extra = q.try_pop(extra);
  assert(!has_extra);

  std::vector<int> counts(total, 0);
  for (auto const &log : logs) {
    for (int val : log) {
      ++counts[val];
    }
  }
  for (int c : counts) {
    assert(c == 1);
  }
}

// 2. 1 Producer || 1 Consumer: strict global FIFO & 0 <-> 1 oscillation
void test_spsc_fifo() { run_mpmc_fifo(1, 1, 20000, 32); }

// 3. 4 Producers || 4 Consumers: balanced MPMC contention & per-producer FIFO
void test_mpmc_balanced_fifo() { run_mpmc_fifo(4, 4, 6000, 0); }

// 4. 2 Paced Producers || 6 Hungry Consumers: scarce-item head == tail race
void test_mpmc_consumer_heavy_empty_race() { run_mpmc_fifo(2, 6, 3000, 4); }

// 5. 6 Producers || 2 Consumers: producer-heavy backlog contention & FIFO
void test_mpmc_producer_heavy_backlog() { run_mpmc_fifo(6, 2, 3000, 0); }

// 6. Mixed Workers (push + pop per thread): move-only payloads & out-var reuse
void test_mixed_push_pop_move_only() {
  assert(MoveOnlyPayload::live.load(std::memory_order_relaxed) == 0);
  {
    Queue<MoveOnlyPayload> q;
    constexpr int WORKERS = 6;
    constexpr int PER_WORKER = 500;
    constexpr int TOTAL = WORKERS * PER_WORKER;

    std::latch start(WORKERS);
    std::vector<std::atomic<int>> seen(TOTAL);

    std::vector<std::thread> workers;
    for (int w = 0; w < WORKERS; ++w) {
      workers.emplace_back([&, w]() {
        start.arrive_and_wait();
        int base = w * PER_WORKER;
        MoveOnlyPayload out(900000 + w);
        int expected_id = out.id;

        auto try_consume = [&]() -> bool {
          bool ok = q.try_pop(out);
          if (ok) {
            assert(out.valid() && out.id < TOTAL);
            expected_id = out.id;
            seen[out.id].fetch_add(1, std::memory_order_relaxed);
          } else {
            assert(out.id == expected_id && out.valid());
          }
          return ok;
        };

        for (int i = 0; i < PER_WORKER; ++i) {
          if (i % 2 == 0) {
            try_consume();
          }
          MoveOnlyPayload in(base + i);
          q.push(std::move(in));
          assert(!in.valid());
          if (i % 2 == 1) {
            try_consume();
          }
        }
        while (true) {
          bool popped = try_consume();
          if (!popped) {
            break;
          }
        }
      });
    }

    for (auto &t : workers) {
      t.join();
    }

    for (int i = 0; i < TOTAL; ++i) {
      assert(seen[i].load(std::memory_order_relaxed) == 1);
    }
  }
  assert(MoveOnlyPayload::live.load(std::memory_order_relaxed) == 0);
}

int main() {
  test_sequential();
  test_spsc_fifo();
  test_mpmc_balanced_fifo();
  test_mpmc_consumer_heavy_empty_race();
  test_mpmc_producer_heavy_backlog();
  test_mixed_push_pop_move_only();
  return 0;
}
