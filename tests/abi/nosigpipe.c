// SPDX-License-Identifier: GPL-3.0-or-later

// F_SETNOSIGPIPE and SO_NOSIGPIPE: which files take it, that it stays with the open file (a
// duplicate has it, another open of the same one does not), and that a write whose reader is
// gone then raises no SIGPIPE.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>

#include "abi.h"

static volatile sig_atomic_t signals;
static void on_pipe(int sig) { (void)sig; ++signals; }

static void flag(const char* what, int fd) {
  char key[80];
  snprintf(key, sizeof key, "%s", what);
  int before = fcntl(fd, F_GETNOSIGPIPE), set = fcntl(fd, F_SETNOSIGPIPE, 1), after = fcntl(fd, F_GETNOSIGPIPE);
  int twin = dup(fd), in_twin = fcntl(twin, F_GETNOSIGPIPE);
  fcntl(twin, F_SETNOSIGPIPE, 0);
  int cleared = fcntl(fd, F_GETNOSIGPIPE);
  int seven = fcntl(fd, F_SETNOSIGPIPE, 7), after_seven = fcntl(fd, F_GETNOSIGPIPE);
  fcntl(fd, F_SETNOSIGPIPE, 0);
  close(twin);
  REC(key, "at first %d, set %d gives %d, in a duplicate %d, cleared there %d, set to 7 %d gives %d", before, set,
      after, in_twin, cleared, seven, after_seven);
}

static void put(const char* key, int fd) {
  int before = signals;
  errno = 0;
  ssize_t n = write(fd, "x", 1);
  int e = n < 0 ? errno : 0;
  REC(key, "%zd errno %d, signals %d", n, e, signals - before);
}

static int option(int fd) {
  int value = -1;
  socklen_t len = sizeof value;
  return getsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &value, &len) ? -errno : value;
}

static void default_action(void) {
  int p[2];
  signal(SIGPIPE, SIG_DFL);
  pipe(p);
  close(p[0]);
  write(p[1], "x", 1);
}

static void default_action_quiet(void) {
  int p[2];
  signal(SIGPIPE, SIG_DFL);
  pipe(p);
  close(p[0]);
  fcntl(p[1], F_SETNOSIGPIPE, 1);
  write(p[1], "x", 1);
}

static void* blocked_sender(void* arg) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  send(*(int*)arg, "x", 1, 0);
  return NULL;
}

static void default_send(void) {
  int pair[2];
  signal(SIGPIPE, SIG_DFL);
  socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
  close(pair[1]);
  send(pair[0], "x", 1, 0);
}

enum operation { plain, to, message };

static void send_broken(const char* key, int fd, enum operation op, int flags) {
  struct iovec vec = {(void*)"x", 1};
  struct msghdr msg = {.msg_iov = &vec, .msg_iovlen = 1};
  int before = signals;
  errno = 0;
  ssize_t n = op == message ? sendmsg(fd, &msg, flags) :
              op == to ? sendto(fd, "x", 1, flags, NULL, 0) : send(fd, "x", 1, flags);
  int e = n < 0 ? errno : 0;
  REC(key, "%zd errno %d, signals %d", n, e, signals - before);
}

int main(void) {
  signal(SIGPIPE, on_pipe);
  const char* tmp = getenv("TMPDIR");
  char dir[512], path[600];
  snprintf(dir, sizeof dir, "%s/abi-nsp.XXXXXX", tmp && *tmp ? tmp : "/tmp");
  mkdtemp(dir);
  snprintf(path, sizeof path, "%s/fifo", dir);
  mkfifo(path, 0600);

  int p[2], s[2];
  pipe(p);
  flag("a pipe's writer", p[1]);
  flag("a pipe's reader", p[0]);
  int reader = open(path, O_RDONLY | O_NONBLOCK), writer = open(path, O_WRONLY | O_NONBLOCK);
  flag("a FIFO", writer);
  int null = open("/dev/null", O_RDWR);
  flag("/dev/null", null);
  int folder = open(dir, O_RDONLY);
  flag("a directory", folder);
  flag("a kqueue", kqueue());
  socketpair(AF_UNIX, SOCK_STREAM, 0, s);
  flag("a socket", s[0]);
  int gone = dup(null);
  close(gone);
  errno = 0;
  int r = fcntl(gone, F_SETNOSIGPIPE, 1);
  REC("set on a closed descriptor", "%d errno %d", r, errno);
  errno = 0;
  r = fcntl(gone, F_GETNOSIGPIPE);
  REC("get on a closed descriptor", "%d errno %d", r, errno);

  fcntl(writer, F_SETNOSIGPIPE, 1);
  int other = open(path, O_WRONLY | O_NONBLOCK);
  REC("another open of the FIFO", "%d", fcntl(other, F_GETNOSIGPIPE));
  close(reader);
  put("write to a FIFO nobody reads", other);
  put("write to it, quiet", writer);

  close(p[0]);
  put("write to a pipe nobody reads", p[1]);
  fcntl(p[1], F_SETNOSIGPIPE, 1);
  put("write to it, quiet, again", p[1]);
  struct iovec v = {(void*)"x", 1};
  int before = signals;
  errno = 0;
  ssize_t n = writev(p[1], &v, 1);
  REC("writev to it, quiet", "%zd errno %d, signals %d", n, errno, signals - before);

  // A SIGPIPE that waits, blocked, from before is not the write's to take.
  sigset_t set, waiting;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  sigprocmask(SIG_BLOCK, &set, NULL);
  put("quiet and blocked", p[1]);
  sigpending(&waiting);
  REC("waiting after it", "%d", sigismember(&waiting, SIGPIPE));
  fcntl(p[1], F_SETNOSIGPIPE, 0);
  put("blocked", p[1]);
  sigpending(&waiting);
  REC("waiting after that", "%d", sigismember(&waiting, SIGPIPE));
  fcntl(p[1], F_SETNOSIGPIPE, 1);
  put("quiet with one waiting", p[1]);
  before = signals;
  sigprocmask(SIG_UNBLOCK, &set, NULL);
  REC("the one that waited", "%d", signals - before);

  abi_child("the default action", default_action);
  abi_child("the default action, quiet", default_action_quiet);

  // A socket's option and its file's flag.
  REC("a new socket's option", "%d", option(s[0]));
  int on = 1, off = 0;
  setsockopt(s[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
  REC("the option set", "option %d, flag %d", option(s[0]), fcntl(s[0], F_GETNOSIGPIPE));
  setsockopt(s[0], SOL_SOCKET, SO_NOSIGPIPE, &off, sizeof off);
  fcntl(s[0], F_SETNOSIGPIPE, 1);
  REC("the flag set", "option %d, flag %d", option(s[0]), fcntl(s[0], F_GETNOSIGPIPE));
  close(s[1]);
  put("write to a quiet socket whose peer is gone", s[0]);
  send_broken("send with the file flag", s[0], plain, 0);
  int t[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, t);
  setsockopt(t[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
  close(t[1]);
  put("write with the option", t[0]);
  send_broken("sendto with the option", t[0], to, 0);
  int alias = dup(t[0]);
  send_broken("sendmsg through a quiet duplicate", alias, message, 0);
  close(alias);
  int u[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, u);
  close(u[1]);
  put("write without it", u[0]);
  send_broken("send without it", u[0], plain, 0);
  send_broken("send with MSG_NOSIGNAL", u[0], plain, MSG_NOSIGNAL);
  send_broken("sendto after a quiet call", u[0], to, 0);
  send_broken("sendmsg with MSG_NOSIGNAL", u[0], message, MSG_NOSIGNAL);
  send_broken("sendmsg without it", u[0], message, 0);
  sigprocmask(SIG_BLOCK, &set, NULL);
  send_broken("send while blocked", u[0], plain, 0);
  send_broken("quiet send with one waiting", u[0], plain, MSG_NOSIGNAL);
  sigpending(&waiting);
  before = signals;
  sigprocmask(SIG_UNBLOCK, &set, NULL);
  REC("pending send signal", "pending %d, delivered %d", sigismember(&waiting, SIGPIPE), signals - before);
  signal(SIGPIPE, SIG_IGN);
  send_broken("send while ignored", u[0], plain, 0);
  signal(SIGPIPE, on_pipe);
  abi_child("send with default action", default_send);

  // The sender masks SIGPIPE and exits before unblocking it. A
  // thread-directed signal would be lost when the worker goes away.
  before = signals;
  pthread_t worker;
  if (pthread_create(&worker, NULL, blocked_sender, &u[0]) == 0) pthread_join(worker, NULL);
  REC("send from a masked worker", "signals %d", signals - before);
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  if (pthread_create(&worker, NULL, blocked_sender, &u[0]) == 0) pthread_join(worker, NULL);
  sigpending(&waiting);
  before = signals;
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
  REC("send with both threads masked", "pending %d, delivered %d", sigismember(&waiting, SIGPIPE), signals - before);
  r = setsockopt(u[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
  int late_error = r ? errno : 0;
  REC("set after peer close", "r=%d errno=%d option=%d", r, late_error, option(u[0]));
  send_broken("send after late set", u[0], plain, 0);

  // No connection has ever existed. A broken stream and a fresh one
  // can have the same host errno, but only the former signals on XNU.
  int fresh = socket(AF_INET, SOCK_STREAM, 0);
  send_broken("send before connect", fresh, plain, 0);
  close(fresh);

  int half[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, half);
  int writer_alias = dup(half[0]);
  shutdown(half[1], SHUT_RD);
  send_broken("peer shut down read", writer_alias, plain, 0);
  shutdown(half[0], SHUT_WR);
  send_broken("local write shutdown through dup", writer_alias, message, 0);
  close(writer_alias);
  close(half[0]);
  close(half[1]);

  // A full shutdown on a still-open peer has different send semantics
  // from its last close. Reuse its descriptor to check the association.
  socketpair(AF_UNIX, SOCK_STREAM, 0, half);
  int peer_alias = dup(half[1]);
  shutdown(half[1], SHUT_RDWR);
  close(half[1]);
  send_broken("peer shut down with one duplicate", half[0], to, 0);
  dup2(null, peer_alias);
  send_broken("peer gone after dup2", half[0], plain, 0);
  close(peer_alias);
  close(half[0]);

  struct sockaddr_un a = {.sun_family = AF_UNIX};
  snprintf(a.sun_path, sizeof a.sun_path, "%s/s", dir);
  a.sun_len = (unsigned char)SUN_LEN(&a);
  int l = socket(AF_UNIX, SOCK_STREAM, 0);
  setsockopt(l, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
  r = bind(l, (struct sockaddr*)&a, sizeof a) | listen(l, 1);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  r |= connect(client, (struct sockaddr*)&a, sizeof a);
  int taken = accept(l, NULL, NULL);
  REC("accepted by a listener with the option", "%d option %d, flag %d", r, option(taken), fcntl(taken, F_GETNOSIGPIPE));

  unlink(a.sun_path);
  unlink(path);
  rmdir(dir);
  ABI_END();
  return 0;
}
