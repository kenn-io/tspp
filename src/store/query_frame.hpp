#pragma once

// Nested query-frame diagnostic buffer.
//
// Diagnostics emitted while evaluating a cacheable query belong to the innermost active frame. When the query writes
// its cached result, the caller reads the frame's diagnostics with peek(frame), attaches them to the store entry, and
// calls popAndDrop(frame). Queries that do not cache call bubble(frame) so their diagnostics roll up to the parent
// frame (or the top-level file walk). Speculative/aborted queries call discard(frame) to drop their diagnostics.

#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include "core/assert.hpp"

namespace tspp::store {

template <class Diag>
class QueryFrameStack {
 public:
  struct Frame {
    size_t start = 0;
    size_t depth = 0;
  };

  Frame push() {
    size_t start = buffer_.size();
    size_t d = frames_.size();
    frames_.push_back(FrameState{.start = start, .heldBack = false});
    return Frame{.start = start, .depth = d};
  }

  bool empty() const { return frames_.empty(); }
  size_t depth() const { return frames_.size(); }
  size_t bufferedCount() const { return buffer_.size(); }

  void emit(Diag diag) { buffer_.push_back(std::move(diag)); }

  // Zero-copy view of diagnostics emitted in `frame` (after any inner frames already popped).
  std::span<const Diag> peek(Frame frame) const {
    verifyTop(frame);
    return std::span<const Diag>(buffer_.data() + frame.start, buffer_.size() - frame.start);
  }

  // True if this frame emitted diagnostics or any nested cached child buffered diagnostics/payloads that have not
  // been committed yet, meaning an enclosing result must not early-publish ahead of commit.
  bool isHeldBack(Frame frame) const {
    verifyTop(frame);
    return frames_.back().heldBack || buffer_.size() > frame.start;
  }

  // Pops `frame` and truncates the buffer back to `frame.start`, dropping its diagnostics (typically after copying
  // peek(frame) into a buffered Task log entry). Propagates hold-back to the enclosing frame if this frame had
  // diagnostics or a held-back child.
  void popAndDrop(Frame frame) {
    verifyTop(frame);
    bool propagate = frames_.back().heldBack || buffer_.size() > frame.start;
    buffer_.resize(frame.start);
    frames_.pop_back();
    if (propagate && !frames_.empty()) {
      frames_.back().heldBack = true;
    }
  }

  // Moves `frame`'s diagnostics out into a vector and pops `frame`, propagating hold-back if non-empty or held back.
  std::vector<Diag> take(Frame frame) {
    verifyTop(frame);
    bool propagate = frames_.back().heldBack || buffer_.size() > frame.start;
    std::vector<Diag> out;
    if (buffer_.size() > frame.start) {
      out.reserve(buffer_.size() - frame.start);
      for (size_t i = frame.start; i < buffer_.size(); ++i) {
        out.push_back(std::move(buffer_[i]));
      }
      buffer_.resize(frame.start);
    }
    frames_.pop_back();
    if (propagate && !frames_.empty()) {
      frames_.back().heldBack = true;
    }
    return out;
  }

  // Pops `frame` without truncating so its diagnostics roll up into the enclosing frame (or top-level file buffer).
  void bubble(Frame frame) {
    verifyTop(frame);
    bool childHeld = frames_.back().heldBack;
    frames_.pop_back();
    if (childHeld && !frames_.empty()) {
      frames_.back().heldBack = true;
    }
  }

  // Drops `frame`'s own diagnostics (speculative or aborted query) and pops `frame`. Does not propagate this frame's
  // discarded diagnostics, while still propagating any already-buffered child hold-back.
  void discard(Frame frame) {
    verifyTop(frame);
    bool childHeld = frames_.back().heldBack;
    buffer_.resize(frame.start);
    frames_.pop_back();
    if (childHeld && !frames_.empty()) {
      frames_.back().heldBack = true;
    }
  }

  // Drains all top-level (file-walk) diagnostics once every query frame has closed.
  std::vector<Diag> drainTopLevel() {
    TSPP_ASSERT(frames_.empty(), "store: query frames still active when draining top-level diagnostics");
    std::vector<Diag> out = std::move(buffer_);
    buffer_.clear();
    return out;
  }

  // Resets all state (e.g. when discarding a task).
  void clear() {
    buffer_.clear();
    frames_.clear();
  }

  // RAII guard: automatically bubbles diagnostics on early return unless committed/discarded explicitly.
  class Scope {
   public:
    explicit Scope(QueryFrameStack& stack) : stack_(stack), frame_(stack.push()) {}
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ~Scope() {
      if (active_) {
        stack_.bubble(frame_);
      }
    }

    std::span<const Diag> peek() const { return stack_.peek(frame_); }
    bool isHeldBack() const { return stack_.isHeldBack(frame_); }
    void commitAndDrop() {
      TSPP_ASSERT(active_, "store: query frame scope already closed");
      active_ = false;
      stack_.popAndDrop(frame_);
    }
    std::vector<Diag> take() {
      TSPP_ASSERT(active_, "store: query frame scope already closed");
      active_ = false;
      return stack_.take(frame_);
    }
    void bubble() {
      TSPP_ASSERT(active_, "store: query frame scope already closed");
      active_ = false;
      stack_.bubble(frame_);
    }
    void discard() {
      TSPP_ASSERT(active_, "store: query frame scope already closed");
      active_ = false;
      stack_.discard(frame_);
    }

   private:
    QueryFrameStack& stack_;
    Frame frame_;
    bool active_ = true;
  };

 private:
  struct FrameState {
    size_t start = 0;
    bool heldBack = false;
  };

  void verifyTop(Frame frame) const {
    TSPP_ASSERT(!frames_.empty() && frames_.size() - 1 == frame.depth && frames_.back().start == frame.start,
                "store: mismatched query frame pop");
  }

  std::vector<Diag> buffer_;
  std::vector<FrameState> frames_;
};

}  // namespace tspp::store
