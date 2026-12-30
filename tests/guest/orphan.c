// SPDX-License-Identifier: GPL-3.0-or-later

// Run with --pid 1 or inside a booted guest. The middle process never
// calls waitpid, so the grandchild must be noticed by its new parent.
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

static int receive_pid(int fd, pid_t* pid) {
  struct pollfd r = {fd, POLLIN, 0};
  return poll(&r, 1, 5000) == 1 && read(fd, pid, sizeof *pid) == sizeof *pid;
}

// A caught or ignored TERM is not an exit. The child deliberately needs
// the sender to finish processing the signal before it can return.
static volatile sig_atomic_t caught;
static void terminate(int sig) { (void)sig; caught = 1; }

static int asynchronous_term(void) {
  int ready[2], release[2];
  if (pipe(ready) || pipe(release)) return 1;
  pid_t pid = fork();
  if (pid < 0) return 2;
  if (!pid) {
    close(ready[0]);
    close(release[1]);
    alarm(5);
    for (int i = 0; i < 2; ++i) {
      signal(SIGTERM, i ? terminate : SIG_IGN);
      char byte = 'x';
      if (write(ready[1], &byte, 1) != 1) _exit(8);
      ssize_t n;
      do { n = read(release[0], &byte, 1); } while (n < 0 && errno == EINTR);
      if (n != 1) _exit(9);
    }
    _exit(caught ? 37 : 10);
  }
  close(ready[1]);
  close(release[0]);
  for (int i = 0; i < 2; ++i) {
    char byte;
    if (read(ready[0], &byte, 1) != 1 || kill(pid, SIGTERM) || waitpid(pid, NULL, WNOHANG) != 0 ||
        write(release[1], &byte, 1) != 1) return 3;
  }
  close(release[1]);
  close(ready[0]);
  int status;
  return waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 37;
}

int main(int argc, char** argv) {
  if (argc == 3) {
    int fd = atoi(argv[2]);
    if (!strcmp(argv[1], "parent")) {
      char* args[] = {argv[0], "child", argv[2], NULL};
      pid_t child;
      if (posix_spawn(&child, argv[0], NULL, NULL, args, environ)) return 1;
    } else {
      pid_t pid = getpid();
      if (write(fd, &pid, sizeof pid) != sizeof pid) return 2;
      for (int i = 0; getppid() != 1 && i < 400; ++i) usleep(10000);
      pid_t parent = getppid();
      if (write(fd, &parent, sizeof parent) != sizeof parent) return 3;
    }
    sleep(15);
    return 4;
  }

  int fds[2];
  if (pipe(fds)) return 5;
  char out[16];
  snprintf(out, sizeof out, "%d", fds[1]);
  char* args[] = {argv[0], "parent", out, NULL};
  pid_t parent, child, adopted_by;
  if (posix_spawn(&parent, argv[0], NULL, NULL, args, environ)) return 6;
  close(fds[1]);
  if (!receive_pid(fds[0], &child) || child <= 1) return 7;
  int kq = kqueue();
  struct kevent ev;
  EV_SET(&ev, parent, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
  if (kevent(kq, &ev, 1, NULL, 0, NULL)) return 8;
  if (kill(parent, SIGTERM)) return 9;
  struct timespec timeout = {5, 0};
  if (kevent(kq, NULL, 0, &ev, 1, &timeout) != 1 || ev.ident != (uintptr_t)parent || !(ev.fflags & NOTE_EXIT))
    return 10;
  int status;
  if (waitpid(parent, &status, WNOHANG) != parent || !WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) return 11;
  if (!receive_pid(fds[0], &adopted_by) || adopted_by != 1) return 12;
  // The reaper can free the adopted child's slot before this watcher runs.
  EV_SET(&ev, child, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT | NOTE_EXITSTATUS | NOTE_EXEC | NOTE_FORK, 0, NULL);
  if (kevent(kq, &ev, 1, NULL, 0, NULL)) return 13;
  if (kill(child, SIGKILL)) return 14;
  if (kevent(kq, NULL, 0, &ev, 1, &timeout) != 1 || ev.ident != (uintptr_t)child || !(ev.fflags & NOTE_EXIT))
    return 15;
  status = (int)ev.data;
  if ((ev.fflags & (NOTE_EXEC | NOTE_FORK)) || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
    return 17;
  if (kill(child, 0) != -1 || errno != ESRCH) return 16;
  if (asynchronous_term()) return 18;
  puts("done");
  return 0;
}
