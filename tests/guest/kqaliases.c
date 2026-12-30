// SPDX-License-Identifier: GPL-3.0-or-later

// Repeat beyond the queue table size. A runtime can register its waker through
// a duplicate, close the original, and still use the copy after fd reuse.
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

int main(void) {
  struct timespec now = {0};
  for (int i = 0; i < 5000; ++i) {
    int q = kqueue();
    int copy = fcntl(q, F_DUPFD_CLOEXEC, 3);
    struct kevent ev;
    if (i == 0) {
      // Match XNU: the status changes even when the ioctl returns ENOTTY.
      // Clearing nonblocking on the alias must not stall an empty poll.
      int off = 0;
      if (fcntl(q, F_GETFL) != O_RDWR ||
          fcntl(copy, F_SETFL, O_NONBLOCK | O_APPEND) != -1 || errno != ENOTTY ||
          fcntl(q, F_GETFL) != (O_RDWR | O_NONBLOCK | O_APPEND) ||
          ioctl(q, FIONBIO, &off) != -1 || errno != ENOTTY ||
          fcntl(copy, F_GETFL) != (O_RDWR | O_APPEND) ||
          fcntl(copy, F_SETFL, 0) != -1 || errno != ENOTTY ||
          kevent(q, NULL, 0, &ev, 1, &now) != 0)
        return 1;
    }
    EV_SET(&ev, 7, EVFILT_USER, EV_ADD | EV_CLEAR | EV_RECEIPT, 0, 0, NULL);
    if (copy < 0 || kevent(copy, &ev, 1, &ev, 1, &now) != 1 || !(ev.flags & EV_ERROR) || ev.data)
      return 1;
    close(q);
    int other = kqueue();
    if (other < 0 || kevent(other, NULL, 0, &ev, 1, &now) != 0) return 1;
    EV_SET(&ev, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    if (kevent(copy, &ev, 1, NULL, 0, &now) || kevent(copy, NULL, 0, &ev, 1, &now) != 1 ||
        ev.ident != 7 || ev.filter != EVFILT_USER || (ev.flags & EV_ERROR))
      return 1;
    close(other);
    close(copy);
  }
  puts("done");
  return 0;
}
