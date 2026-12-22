#include "driver/output.hpp"

#include <poll.h>
#include <unistd.h>

#include <cerrno>

namespace tspp::driver {

namespace {

constexpr size_t kBufferSize = size_t{64} * 1024;

int writeAll(int fd, std::string_view text) {
  while (!text.empty()) {
    ssize_t n = ::write(fd, text.data(), text.size());
    if (n >= 0) {
      text.remove_prefix(static_cast<size_t>(n));
      continue;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      return errno;
    }
    // A closed reader or a bad descriptor also ends the wait, and the next write reports it.
    pollfd ready{.fd = fd, .events = POLLOUT, .revents = 0};
    if (::poll(&ready, 1, -1) < 0 && errno != EINTR) {
      return errno;
    }
  }
  return 0;
}

}  // namespace

void Output::write(std::string_view text) {
  if (error_ != 0) {
    return;
  }
  buffer_ += text;
  if (buffer_.size() >= kBufferSize) {
    flush();
  }
}

int Output::flush() {
  if (error_ == 0) {
    error_ = writeAll(fd_, buffer_);
  }
  buffer_.clear();
  return error_;
}

}  // namespace tspp::driver
