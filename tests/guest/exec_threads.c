// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise exec in the process that owns the threads. Forking first would
// discard those threads and hide an incomplete exec implementation.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/event.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

extern char **environ;
static int pipes[2];
static mach_port_t port;
static atomic_uint ready;
static atomic_ulong ticks;

static void *peer(void *arg) {
  atomic_fetch_add(&ready, 1);
  switch ((intptr_t)arg) {
    case 0:
      for (;;) atomic_fetch_add_explicit(&ticks, 1, memory_order_relaxed);
    case 1: {
      char ch;
      read(pipes[0], &ch, 1);
      break;
    }
    case 2: {
      mach_msg_empty_rcv_t msg;
      mach_msg(&msg.header, MACH_RCV_MSG, 0, sizeof msg, port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      break;
    }
    case 4: {
      struct kevent event;
      kevent(kqueue(), NULL, 0, &event, 1, NULL);
      break;
    }
    case 5: {
      sigset_t mask;
      sigfillset(&mask);
      sigsuspend(&mask);
      break;
    }
    case 6: {
      semaphore_t sem;
      if (semaphore_create(mach_task_self(), &sem, SYNC_POLICY_FIFO, 0)) _exit(14);
      semaphore_wait(sem);
      break;
    }
    case 3:
      // A suspended start must never enter this function.
      _exit(18);
  }
  _exit(19);
}

static void *replace(void *arg) {
  char **av = arg;
  execve(av[0], av, environ);
  perror("execve");
  _exit(20);
}

static void work(void *arg) {
  dispatch_semaphore_signal(arg);
}

int main(int argc, char **argv) {
  int step = argc > 1 ? atoi(argv[1]) : 0;
  if (step && getpid() != atoi(argv[2])) return 1;
  if (step) {
    thread_act_array_t names = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &names, &count) || count != 1) return 2;
    mach_port_deallocate(mach_task_self(), names[0]);
    vm_deallocate(mach_task_self(), (vm_address_t)names, sizeof(*names));
    close(atoi(argv[3]));
    close(atoi(argv[4]));
  }
  // The new workqueue can serve requests independently of old idle workers.
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  dispatch_async_f(dispatch_get_global_queue(0, 0), sem, work);
  if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC))) return 3;
  if (step == 4) {
    puts("done");
    return 0;
  }
  if (pipe(pipes) || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port)) return 4;
  pthread_t t;
  for (intptr_t i = 0; i < 3; ++i)
    if (pthread_create(&t, NULL, peer, (void *)i)) return 5;
  if (pthread_create_suspended_np(&t, NULL, peer, (void *)3)) return 6;
  for (intptr_t i = 4; i <= 6; ++i)
    if (pthread_create(&t, NULL, peer, (void *)i)) return 10;
  while (atomic_load(&ready) != 6) usleep(1000);

  char next[12], pid[12], rd[12], wr[12];
  snprintf(next, sizeof next, "%d", step + 1);
  snprintf(pid, sizeof pid, "%d", getpid());
  snprintf(rd, sizeof rd, "%d", pipes[0]);
  snprintf(wr, sizeof wr, "%d", pipes[1]);
  char *av[] = {argv[0], next, pid, rd, wr, NULL};
  unsigned long before = atomic_load(&ticks);
  if (execve("/usr/local/bin/no-such-exec-image", av, environ) != -1 || errno != ENOENT) return 7;
  usleep(10000);
  if (atomic_load(&ticks) == before) return 8;
  if (step == 2) {
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC)) return 11;
    // A later failure must leave earlier close/open actions unapplied, and
    // must not retire the threads still executing this image.
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_addclose(&actions, pipes[1]) ||
        posix_spawn_file_actions_addopen(&actions, pipes[1], "/dev/null", O_RDONLY, 0) ||
        posix_spawn_file_actions_addopen(&actions, 0, "/usr/local/bin/no-such-input", O_RDONLY, 0)) return 13;
    int error = posix_spawn(NULL, argv[0], &actions, &attr, av, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error != ENOENT || (fcntl(pipes[1], F_GETFL) & O_ACCMODE) != O_WRONLY) return 14;
    before = atomic_load(&ticks);
    usleep(10000);
    if (before == atomic_load(&ticks)) return 15;
    if (posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0)) return 16;
    posix_spawn(NULL, argv[0], &actions, &attr, av, environ);
    return 12;
  }
  if (step == 1) {
    if (pthread_create(&t, NULL, replace, av)) return 9;
    for (;;) pause();
  }
  replace(av);
}
