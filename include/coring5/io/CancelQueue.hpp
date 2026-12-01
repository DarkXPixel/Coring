#pragma once

#include <cassert>

namespace Coring5 {

// One retry node per stable owner slot. Unlinking a retired owner takes O(1)
// and leaves no queued reference that could survive reuse of its slot.
template <class Ref> class CancelQueue {
public:
  struct Node {
    Ref ref{};
    Node *prev{this};
    Node *next{this};

    Node() = default;
    Node(const Node &) = delete;
    Node &operator=(const Node &) = delete;
    ~Node() { unlink(); }

    void unlink() noexcept {
      prev->next = next;
      next->prev = prev;
      prev = next = this;
    }
  };

  void push(Node &node) noexcept {
    assert(node.next == &node);
    node.prev = head_.prev;
    node.next = &head_;
    head_.prev->next = &node;
    head_.prev = &node;
  }

  [[nodiscard]] bool empty() const noexcept { return head_.next == &head_; }

  template <class Retry> unsigned run(unsigned budget, Retry retry) {
    if (empty()) {
      return 0;
    }
    unsigned visits = 0;
    // Move this pass's entries behind a marker when they need another retry.
    // That prevents a short queue from being visited repeatedly in one pass.
    Node marker;
    push(marker);
    while (visits < budget && head_.next != &marker) {
      auto &node = *head_.next;
      node.unlink();
      ++visits;
      if (!retry(node.ref)) {
        push(node);
      }
    }
    return visits;
  }

private:
  Node head_;
};

} // namespace Coring5
