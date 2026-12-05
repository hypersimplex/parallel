#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace prlll {

struct EpochInfo {
  static constexpr uint64_t INACTIVE = std::numeric_limits<uint64_t>::max();

  struct alignas(64) EpochPadded {
    std::atomic<uint64_t> epoch{INACTIVE};
  };

  explicit EpochInfo(size_t num_threads) : epoch_local(num_threads) {}

  EpochInfo(EpochInfo const &) = delete;
  EpochInfo &operator=(EpochInfo const &) = delete;
  EpochInfo(EpochInfo &&) = delete;
  EpochInfo &operator=(EpochInfo &&) = delete;

  uint64_t get_global_epoch() const {
    return epoch_global.epoch.load(std::memory_order_acquire);
  }

  uint64_t get_retire_epoch() const {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return epoch_global.epoch.load(std::memory_order_acquire);
  }

  void mark_inactive(size_t idx_thread) {
    epoch_local[idx_thread].epoch.store(INACTIVE, std::memory_order_release);
  }

  // sync local epoch from global epoch and return that epoch
  uint64_t update_local_epoch(size_t idx_thread) {

    uint64_t e = epoch_global.epoch.load(std::memory_order_acquire);

    epoch_local[idx_thread].epoch.store(e, std::memory_order_release);

    // to be correct, use a fence to ensure memory operations are not
    // re-ordered wrt. this fence
    //
    // eg: for ordering between `epoch_global.epoch.load` and
    // ListSet's `head->next.load`
    //
    // and ordering between `epoch_local[idx_thread].epoch.store` and
    // ListSet's `head->next.load`
    std::atomic_thread_fence(std::memory_order_seq_cst);

    return e;
  }

  void try_advance_epoch_global() {

    uint64_t e = epoch_global.epoch.load(std::memory_order_acquire);

    // ensure `epoch_global.load` before the epoch_local scan in the global
    // seq_cst timeline
    std::atomic_thread_fence(std::memory_order_seq_cst);

    for (auto &i : epoch_local) {
      uint64_t e_local = i.epoch.load(std::memory_order_acquire);
      if (e_local != INACTIVE && e_local != e) {
        // fail
        return;
      }
    }

    // try advance global epoch
    uint64_t e_global_next =
        e + 1; // assumes uint64_t is large enough for no wrap-around

    // failure for the current thread if another thread tries to advance as
    // well, which is harmless
    epoch_global.epoch.compare_exchange_strong(
        e, e_global_next, std::memory_order_seq_cst, std::memory_order_relaxed);
  }

private:
  EpochPadded epoch_global{0};
  std::vector<EpochPadded> epoch_local;
};

template <class TyInner> class MutexWrapper;

/// a type to indicate that we have ownership of the wrapped item
/// and it automatically releases ownership when done;
///
/// use ->/arrow to accessing the wrapped item
template <class TyInner> class LockGuard {
public:
  // invariant on construction: assumed that bucket's mtx has been acquired with
  // lk_
  LockGuard(std::shared_ptr<MutexWrapper<TyInner>> wrapper,
            std::unique_lock<std::mutex> &&lk_)
      : mtx_wrapper(std::move(wrapper)), lk(std::move(lk_)) {}

  LockGuard(LockGuard const &) = delete;
  LockGuard &operator=(LockGuard const &) = delete;

  // moves are totally valid
  LockGuard(LockGuard &&other) {
    lk = std::move(other.lk);
    mtx_wrapper = std::move(other.mtx_wrapper);
  }
  LockGuard &operator=(LockGuard &&other) {
    lk = std::move(other.lk);
    mtx_wrapper = std::move(other.mtx_wrapper);
    return *this;
  }

  ~LockGuard() = default;

  // allow calling methods and accessing members via arrow (`->`)
  //
  // note: user is responsible for not moving the inner item/field out
  // if the original TyInner or its field is movable; eg. do not do the
  // following:
  // `std::move(guard->field)` or `std::move(*guard.operator->())`
  TyInner *operator->() noexcept { return &mtx_wrapper->inner; }
  TyInner const *operator->() const noexcept { return &mtx_wrapper->inner; }

private:
  std::shared_ptr<MutexWrapper<TyInner>> mtx_wrapper;

  std::unique_lock<std::mutex> lk;
};

template <class TyInner>
class MutexWrapper
    : public std::enable_shared_from_this<MutexWrapper<TyInner>> {
public:
  // not movable and not copyable; this is required since it is composed of a
  // mutex
  MutexWrapper(MutexWrapper const &) = delete;
  MutexWrapper &operator=(MutexWrapper const &) = delete;
  MutexWrapper(MutexWrapper &&) = delete;
  MutexWrapper &operator=(MutexWrapper &&) = delete;

  // perfect forwarding for inner wrapped type
  MutexWrapper(auto &&...args) : inner(std::forward<decltype(args)>(args)...) {}

  ~MutexWrapper() {}

  LockGuard<TyInner> lock() {
    std::unique_lock<std::mutex> lk(mtx);
    return LockGuard(this->shared_from_this(), std::move(lk));
  }

  std::optional<LockGuard<TyInner>> try_lock() {
    std::unique_lock<std::mutex> lk(mtx, std::defer_lock);
    if (lk.try_lock()) {
      return LockGuard(this->shared_from_this(), std::move(lk));
    }
    return std::nullopt;
  }

private:
  std::mutex mtx;

  TyInner inner;

  friend class LockGuard<TyInner>;
};

} // namespace prlll
