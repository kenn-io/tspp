#pragma once

// Where the command line writes its results. The descriptor may be shared with other processes that make it
// non-blocking at any time, as Node does with a pipe its children inherit, so a full pipe is waited on.

#include <string>
#include <string_view>

namespace tspp::driver {

class Output {
 public:
  explicit Output(int fd) : fd_(fd) {}
  Output(const Output&) = delete;
  Output& operator=(const Output&) = delete;

  void write(std::string_view text);
  // Writes what is buffered. Returns 0, or the errno of the first write that failed, after which nothing more was
  // written.
  int flush();

 private:
  int fd_;
  int error_ = 0;
  std::string buffer_;
};

}  // namespace tspp::driver
