#pragma once

// A Go slice where nil and empty differ. Go code tests `s == nil`, JSON output omits nil slices but prints empty
// ones, and core.Filter returns a non-nil empty slice when it drops every element, so code ported from Go that
// depends on the difference keeps it with Slice. A default-constructed Slice is nil; appending makes it non-nil.

#include <cstddef>
#include <initializer_list>
#include <utility>
#include <vector>

namespace tspp::core {

template <class T>
class Slice {
 public:
  using value_type = T;
  using iterator = typename std::vector<T>::iterator;
  using const_iterator = typename std::vector<T>::const_iterator;

  // nil
  Slice() = default;
  Slice(std::initializer_list<T> items) : items_(items), nil_(false) {}
  explicit Slice(std::vector<T> items) : items_(std::move(items)), nil_(false) {}

  // Go make([]T, n): a non-nil slice of n zero values.
  static Slice make(size_t n = 0) { return Slice(std::vector<T>(n)); }

  bool isNil() const { return nil_; }
  size_t size() const { return items_.size(); }
  bool empty() const { return items_.empty(); }

  T& operator[](size_t i) { return items_[i]; }
  const T& operator[](size_t i) const { return items_[i]; }
  T& back() { return items_.back(); }
  const T& back() const { return items_.back(); }
  iterator begin() { return items_.begin(); }
  iterator end() { return items_.end(); }
  const_iterator begin() const { return items_.begin(); }
  const_iterator end() const { return items_.end(); }

  // Go append: the result is non-nil.
  void push_back(T value) {
    nil_ = false;
    items_.push_back(std::move(value));
  }
  void reserve(size_t n) { items_.reserve(n); }
  iterator erase(const_iterator position) { return items_.erase(position); }

  std::vector<T>& items() { return items_; }
  const std::vector<T>& items() const { return items_; }

  // Go slices.Equal: element-wise; a nil and an empty slice are equal.
  friend bool operator==(const Slice& a, const Slice& b) { return a.items_ == b.items_; }

 private:
  std::vector<T> items_;
  bool nil_ = true;
};

}  // namespace tspp::core
