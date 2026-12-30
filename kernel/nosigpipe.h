// SPDX-License-Identifier: GPL-3.0-or-later

// F_SETNOSIGPIPE and SO_NOSIGPIPE: a write to an open file whose reader is gone answers EPIPE and
// raises no SIGPIPE. XNU keeps it with the open file, which duplicates and children share.
#pragma once
#include <signal.h>

// Flags kept on the Linux open file description follow dup, fork and fileports.
namespace idroid::socket_flags {
enum : int { NoPipe = 1, GuestDualStack = 2, PendingReuse = 4, Unconnected = 8, WriteShut = 16 };
int get(int fd);
int update(int fd, int mask, bool on);
}

namespace idroid::nosigpipe {

void init();  // in the first process, once the shared arena is there

// As fcntl answers: 0 or 1, or -1 with errno.
int get(int fd);
int set(int fd, bool on);

// Held around a write to `fd`: takes the SIGPIPE it raised, where the file is one of these.
class Quiet {
 public:
  explicit Quiet(int fd);
  ~Quiet();
  Quiet(const Quiet&) = delete;
  Quiet& operator=(const Quiet&) = delete;

 private:
  bool on_ = false, was_pending_ = false;
  sigset_t old_;
};

}  // namespace idroid::nosigpipe
