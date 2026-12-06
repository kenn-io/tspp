#include "core/stack.hpp"

#include <pthread.h>

#include <cstring>
#include <string>

#include "core/assert.hpp"

namespace tspp::core {

namespace {

void* trampoline(void* arg) {
  (*static_cast<FunctionRef<void()>*>(arg))();
  return nullptr;
}

void check(int err, const char* what) {
  if (err != 0) {
    fatal(std::string(what) + ": " + std::strerror(err));
  }
}

}  // namespace

void callWithStack(size_t stackSize, FunctionRef<void()> fn) {
  pthread_attr_t attr;
  check(pthread_attr_init(&attr), "pthread_attr_init");
  check(pthread_attr_setstacksize(&attr, stackSize), "pthread_attr_setstacksize");
  pthread_t thread;
  check(pthread_create(&thread, &attr, trampoline, &fn), "pthread_create");
  pthread_attr_destroy(&attr);
  check(pthread_join(thread, nullptr), "pthread_join");
}

}  // namespace tspp::core
