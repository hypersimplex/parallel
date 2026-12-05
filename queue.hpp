//! queue with locks at enqueue and dequeue sides

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace prlll {

template <class TyItem> class Queue {
public:
  struct Node {
    TyItem item{};
    std::atomic<Node *> next{nullptr};
  };

  Queue(Queue &&) = delete;
  Queue(Queue const &) = delete;
  Queue &operator=(Queue &&) = delete;
  Queue &operator=(Queue const &) = delete;

  Queue() {
    // make a sentinel node
    auto new_node = new Node;
    head = tail = new_node;
  }

  // user needs to make sure no more threads are accessing the queue
  ~Queue() {
    Node *node = head;
    while (node) {
      Node *next = node->next.load();
      delete node;
      node = next;
    }
  }

  // unconditional push
  void push(TyItem &&item) {
    // push to tail
    auto new_node = new Node{.item = std::move(item)};
    {
      // use `mtx_tail` to serialize enqueue
      std::scoped_lock<std::mutex> lk(mtx_tail);

      Node *node_tail = tail;

      // use `node_tail->next.store(..)` to establish
      // happens before relation with:
      // `node_head->next.load(..)` in `try_pop` method
      //
      // when this is complete, the item is linked into the list
      // and accessible from head
      node_tail->next.store(new_node, std::memory_order_release);

      // old tail is never referenced again by enqueuing thread
      tail = new_node;
    }
  }

  // returns true and sets item if queue is not empty
  // otherwise returns false
  bool try_pop(TyItem &item) {
    // pop from head
    {
      // use `mtx_head` to serialize dequeue
      std::scoped_lock<std::mutex> lk(mtx_head);

      // skip value in the sentinel node
      Node *node_head = head;

      // sync with release from `push` method
      Node *next_node = node_head->next.load(std::memory_order_acquire);

      if (next_node == nullptr) {
        // empty
        return false;
      }

      item = std::move(next_node->item);

      // update sentinel node
      head = next_node;

      // recycle old sentinel node
      delete node_head;
    }
    return true;
  }

private:
  Node *head;
  Node *tail;

  std::mutex mtx_head;
  std::mutex mtx_tail;
};

} // namespace prlll
