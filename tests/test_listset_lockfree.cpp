#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <deque>
#include <thread>
#include <vector>

#include "listset_lockfree.hpp"

using namespace std;
using namespace prlll;

struct MoveOnly {
  int key = 0;

  MoveOnly() = default;
  explicit MoveOnly(int k) : key(k) {}
  MoveOnly(MoveOnly const &) = delete;
  MoveOnly &operator=(MoveOnly const &) = delete;
  MoveOnly(MoveOnly &&) = default;
  MoveOnly &operator=(MoveOnly &&) = default;

  auto operator<=>(MoveOnly const &) const = default;
};

struct alignas(64) OverAligned {
  int key = 0;

  OverAligned() = default;
  explicit OverAligned(int k) : key(k) {}
  auto operator<=>(OverAligned const &) const = default;
};

struct alignas(64) IntRecycle {
  deque<pair<uint64_t, ListSet<int>::Node *>> list;
};

void test_sequential() {
  EpochInfo epoch_info(1);
  ListSet<int> l;
  deque<pair<uint64_t, ListSet<int>::Node *>> recycle;

  epoch_info.update_local_epoch(0);

  assert(!l.contains(0, epoch_info, recycle));
  assert(!l.remove(0, epoch_info, recycle));

  assert(l.add(10, epoch_info, recycle));
  assert(l.add(0, epoch_info, recycle));
  assert(l.add(20, epoch_info, recycle));
  assert(l.add(int(INT_MIN), epoch_info, recycle));
  assert(l.add(int(INT_MAX), epoch_info, recycle));

  assert(l.contains(0, epoch_info, recycle));
  assert(l.contains(10, epoch_info, recycle));
  assert(l.contains(20, epoch_info, recycle));
  assert(!l.add(0, epoch_info, recycle));
  assert(!l.add(10, epoch_info, recycle));
  assert(!l.add(int(INT_MAX), epoch_info, recycle));
  assert(!l.contains(15, epoch_info, recycle));
  assert(!l.remove(15, epoch_info, recycle));

  assert(l.remove(10, epoch_info, recycle));
  assert(l.remove(INT_MIN, epoch_info, recycle));
  assert(l.remove(INT_MAX, epoch_info, recycle));
  assert(l.remove(0, epoch_info, recycle));
  assert(l.remove(20, epoch_info, recycle));
  assert(!l.remove(10, epoch_info, recycle));
  assert(!l.contains(10, epoch_info, recycle));

  assert(l.add(10, epoch_info, recycle));
  assert(l.contains(10, epoch_info, recycle));
  assert(l.remove(10, epoch_info, recycle));
  assert(!l.contains(10, epoch_info, recycle));

  // two quiescent-state advances make all retired nodes safe to reclaim
  assert(!recycle.empty());
  for (int step = 0; step < 2; ++step) {
    epoch_info.update_local_epoch(0);
    epoch_info.try_advance_epoch_global();
  }
  assert(ListSet<int>::reclaim_safe(epoch_info, recycle) > 0);
  assert(recycle.empty());

  epoch_info.mark_inactive(0);
}

void test_move_only() {
  EpochInfo epoch_info(1);
  ListSet<MoveOnly> l;
  deque<pair<uint64_t, ListSet<MoveOnly>::Node *>> recycle;

  epoch_info.update_local_epoch(0);

  assert(l.add(MoveOnly(2), epoch_info, recycle));
  assert(l.add(MoveOnly(1), epoch_info, recycle));
  assert(!l.add(MoveOnly(2), epoch_info, recycle));
  assert(l.contains(MoveOnly(1), epoch_info, recycle));
  assert(l.remove(MoveOnly(1), epoch_info, recycle));
  assert(!l.contains(MoveOnly(1), epoch_info, recycle));

  epoch_info.mark_inactive(0);
  ListSet<MoveOnly>::drain_recycle_list(recycle);
}

void test_overaligned() {
  using Node = ListSet<OverAligned>::Node;
  static_assert(alignof(Node) == alignof(OverAligned));

  EpochInfo epoch_info(1);
  ListSet<OverAligned> l;
  deque<pair<uint64_t, Node *>> recycle;

  epoch_info.update_local_epoch(0);

  assert(l.add(OverAligned(2), epoch_info, recycle));
  assert(l.add(OverAligned(1), epoch_info, recycle));

  {
    auto [prev, cur] = l.find(OverAligned(1), epoch_info, recycle);
    assert(prev != nullptr);
    assert(cur != nullptr);
    assert(reinterpret_cast<uintptr_t>(prev) % alignof(Node) == 0);
    assert(reinterpret_cast<uintptr_t>(cur) % alignof(Node) == 0);
  }

  assert(l.contains(OverAligned(1), epoch_info, recycle));
  assert(l.remove(OverAligned(1), epoch_info, recycle));
  assert(!l.contains(OverAligned(1), epoch_info, recycle));
  assert(l.contains(OverAligned(2), epoch_info, recycle));

  {
    auto [prev, cur] = l.find(OverAligned(2), epoch_info, recycle);
    assert(prev != nullptr);
    assert(cur != nullptr);
    assert(reinterpret_cast<uintptr_t>(cur) % alignof(Node) == 0);
  }

  epoch_info.mark_inactive(0);
  ListSet<OverAligned>::drain_recycle_list(recycle);
}

void test_concurrent_shared_keys() {
  constexpr int NUM_THREADS = 8;
  constexpr int NUM_KEYS = 100;
  constexpr int QUIESCENT_INTERVAL = 8;

  EpochInfo epoch_info(NUM_THREADS);
  ListSet<int> l;
  vector<IntRecycle> recycles(NUM_THREADS);

  vector<atomic<int>> add_wins(NUM_KEYS);
  vector<atomic<int>> rem_wins(NUM_KEYS);

  vector<thread> threads;
  for (int t = 0; t < NUM_THREADS; ++t) {
    threads.emplace_back([&l, &epoch_info, &recycles, &add_wins, t]() {
      epoch_info.update_local_epoch(t);

      for (int i = 0; i < NUM_KEYS; ++i) {
        int k = (t % 2 == 0) ? i : (NUM_KEYS - 1 - i);
        if (l.add(int(k), epoch_info, recycles[t].list)) {
          add_wins[k].fetch_add(1, memory_order_relaxed);
        }
        assert(l.contains(k, epoch_info, recycles[t].list));

        if (i % QUIESCENT_INTERVAL == 0) {
          epoch_info.update_local_epoch(t);
          epoch_info.try_advance_epoch_global();
          ListSet<int>::reclaim_safe(epoch_info, recycles[t].list);
        }
      }

      epoch_info.mark_inactive(t);
    });
  }
  for (auto &th : threads) {
    th.join();
  }
  for (int k = 0; k < NUM_KEYS; ++k) {
    assert(add_wins[k].load(memory_order_relaxed) == 1);
  }

  threads.clear();
  for (int t = 0; t < NUM_THREADS; ++t) {
    threads.emplace_back([&l, &epoch_info, &recycles, &rem_wins, t]() {
      epoch_info.update_local_epoch(t);

      for (int i = 0; i < NUM_KEYS; ++i) {
        int k = (t % 2 == 0) ? i : (NUM_KEYS - 1 - i);
        if (l.remove(k, epoch_info, recycles[t].list)) {
          rem_wins[k].fetch_add(1, memory_order_relaxed);
        }

        if (i % QUIESCENT_INTERVAL == 0) {
          epoch_info.update_local_epoch(t);
          epoch_info.try_advance_epoch_global();
          ListSet<int>::reclaim_safe(epoch_info, recycles[t].list);
        }
      }

      epoch_info.mark_inactive(t);
    });
  }
  for (auto &th : threads) {
    th.join();
  }

  epoch_info.update_local_epoch(0);
  for (int k = 0; k < NUM_KEYS; ++k) {
    assert(rem_wins[k].load(memory_order_relaxed) == 1);
    assert(!l.contains(k, epoch_info, recycles[0].list));
  }
  epoch_info.mark_inactive(0);

  for (auto &r : recycles) {
    ListSet<int>::drain_recycle_list(r.list);
  }
}

void test_concurrent_disjoint_keys() {
  constexpr int NUM_THREADS = 8;
  constexpr int KEYS_PER_THREAD = 100;
  constexpr int ROUNDS = 2;
  constexpr int QUIESCENT_INTERVAL = 8;

  EpochInfo epoch_info(NUM_THREADS);
  ListSet<int> l;
  vector<IntRecycle> recycles(NUM_THREADS);
  atomic<size_t> reclaimed_midflight{0};

  vector<thread> threads;
  for (int t = 0; t < NUM_THREADS; ++t) {
    threads.emplace_back(
        [&l, &epoch_info, &recycles, &reclaimed_midflight, t]() {
          epoch_info.update_local_epoch(t);

          for (int r = 0; r < ROUNDS; ++r) {
            for (int i = 0; i < KEYS_PER_THREAD; ++i) {
              int k = i * NUM_THREADS + t;
              assert(l.add(int(k), epoch_info, recycles[t].list));
              assert(l.contains(k, epoch_info, recycles[t].list));

              if (i % QUIESCENT_INTERVAL == 0) {
                epoch_info.update_local_epoch(t);
                epoch_info.try_advance_epoch_global();
                reclaimed_midflight.fetch_add(
                    ListSet<int>::reclaim_safe(epoch_info, recycles[t].list),
                    memory_order_relaxed);
              }
            }
            for (int i = 0; i < KEYS_PER_THREAD; ++i) {
              int k = i * NUM_THREADS + t;
              assert(l.contains(k, epoch_info, recycles[t].list));
              assert(l.remove(k, epoch_info, recycles[t].list));
              assert(!l.contains(k, epoch_info, recycles[t].list));

              if (i % QUIESCENT_INTERVAL == 0) {
                epoch_info.update_local_epoch(t);
                epoch_info.try_advance_epoch_global();
                reclaimed_midflight.fetch_add(
                    ListSet<int>::reclaim_safe(epoch_info, recycles[t].list),
                    memory_order_relaxed);
              }
            }
          }

          epoch_info.mark_inactive(t);
        });
  }
  for (auto &th : threads) {
    th.join();
  }

  assert(reclaimed_midflight.load(memory_order_relaxed) > 0);

  epoch_info.update_local_epoch(0);
  for (int k = 0; k < NUM_THREADS * KEYS_PER_THREAD; ++k) {
    assert(!l.contains(k, epoch_info, recycles[0].list));
  }
  epoch_info.mark_inactive(0);

  for (auto &r : recycles) {
    ListSet<int>::drain_recycle_list(r.list);
  }
}

int main() {
  test_sequential();
  test_move_only();
  test_overaligned();
  test_concurrent_shared_keys();
  test_concurrent_disjoint_keys();
  return 0;
}
