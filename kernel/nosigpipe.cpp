// SPDX-License-Identifier: GPL-3.0-or-later

#include "nosigpipe.h"

#include <errno.h>
#include <fcntl.h>
#include <time.h>

#include <atomic>

#include "shm.h"
#include "trap.h"

namespace idroid::socket_flags {
static shm::Lock* lock;
// No guest file uses host O_ASYNC. F_SETSIG gives us a small per-open-file
// field whose lifetime is managed by Linux, even across descriptor reuse.
int get(int fd) { return fcntl(fd, F_GETSIG); }

int update(int fd, int mask, bool on) {
  // A process holding a dup can change SO_NOSIGPIPE during a bind.
  shm::Hold hold(*lock);
  int flags = get(fd);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETSIG, on ? flags | mask : flags & ~mask);
}
}  // namespace idroid::socket_flags

namespace idroid::nosigpipe {
namespace {

// Whether any process ever set one: until then a write asks nothing.
std::atomic<uint32_t>* g_used = nullptr;

sigset_t only_sigpipe() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  return set;
}

bool pending() {
  sigset_t set;
  return sigpending(&set) == 0 && sigismember(&set, SIGPIPE) == 1;
}

}  // namespace

void init() {
  socket_flags::lock = shm::make<shm::Lock>();
  g_used = shm::make<std::atomic<uint32_t>>();
}

int get(int fd) {
  int flags = socket_flags::get(fd);
  return flags < 0 ? -1 : flags & socket_flags::NoPipe;
}

int set(int fd, bool on) {
  // A closed stream rejects both spellings of this option, but a
  // pipe with no reader must still accept F_SETNOSIGPIPE.
  if (trap::net_stream_disconnected(fd)) {
    errno = EINVAL;
    return -1;
  }
  if (on && g_used) g_used->store(1, std::memory_order_release);
  return socket_flags::update(fd, socket_flags::NoPipe, on);
}

Quiet::Quiet(int fd) {
  if (!g_used || !g_used->load(std::memory_order_acquire)) return;
  const int before = errno;
  if (get(fd) == 1) {
    const sigset_t set = only_sigpipe();
    on_ = pthread_sigmask(SIG_BLOCK, &set, &old_) == 0;
    was_pending_ = on_ && pending();
  }
  errno = before;
}

Quiet::~Quiet() {
  if (!on_) return;
  const int before = errno;
  if (!was_pending_ && pending()) {
    const sigset_t set = only_sigpipe();
    const timespec now{};
    while (sigtimedwait(&set, nullptr, &now) < 0 && errno == EINTR) {}
  }
  if (sigismember(&old_, SIGPIPE) == 0) {
    const sigset_t set = only_sigpipe();
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
  }
  errno = before;
}

}  // namespace idroid::nosigpipe
