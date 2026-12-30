// SPDX-License-Identifier: GPL-3.0-or-later

// __disable_threadsignal, which pthread_exit calls first: no signal is delivered to the
// calling thread from then on (it is ending), so one sent to the process is taken by another
// thread. Recorded: the call's answer, which thread a process signal then reaches, and the
// mask the thread still reports.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/event.h>
#include <sys/select.h>
#include <unistd.h>

#include "abi.h"

extern int __disable_threadsignal(int);

static pthread_t main_thread;
static volatile pthread_t caught_on;
static volatile int caught;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int stage;

static void on_usr1(int sig) {
  (void)sig;
  caught_on = pthread_self();
  ++caught;
}

// Keep the main thread eligible throughout. A process-directed send
// could wake it and lose both the worker's mask and its thread identity.
static void* self_post(void* arg) {
  pthread_t self = pthread_self();
  sigset_t set, pending;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  int queue = kqueue();
  struct kevent watch, event;
  EV_SET(&watch, SIGUSR1, EVFILT_SIGNAL, EV_ADD | EV_CLEAR, 0, 0, NULL);
  if (queue < 0 || kevent(queue, &watch, 1, NULL, 0, NULL)) _exit(4);
  caught = 0;
  int r = pthread_kill(self, 0);
  REC("probe", "r=%d caught=%d", r, caught);
  REC("invalid number", "r=%d", pthread_kill(self, 32));
  r = pthread_kill(self, SIGUSR1);
  REC("self", "r=%d count=%d on self=%d", r, caught, caught && pthread_equal(caught_on, self));
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  int first = pthread_kill(self, SIGUSR1);
  int second = pthread_kill(self, SIGUSR1);
  sigpending(&pending);
  REC("masked twice", "r=%d/%d count=%d pending=%d", first, second, caught, sigismember(&pending, SIGUSR1));
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
  sigpending(&pending);
  REC("unmasked", "count=%d on self=%d pending=%d", caught, pthread_equal(caught_on, self),
      sigismember(&pending, SIGUSR1));
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  r = pthread_kill(self, SIGUSR1);
  sigpending(&pending);
  int taken = 0;
  if (sigismember(&pending, SIGUSR1)) sigwait(&set, &taken);
  REC("self sigwait", "r=%d taken=%d count=%d", r, taken, caught);
  signal(SIGUSR1, SIG_IGN);
  r = pthread_kill(self, SIGUSR1);
  sigpending(&pending);
  REC("ignored while masked", "r=%d pending=%d", r, sigismember(&pending, SIGUSR1));
  struct timespec zero = {0};
  REC("process events for self", "%d", kevent(queue, NULL, 0, &event, 1, &zero));
  close(queue);
  signal(SIGUSR1, on_usr1);
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
  __disable_threadsignal(1);
  r = pthread_kill(self, SIGUSR1);
  REC("self while retiring", "r=%d count=%d", r, caught);
  return NULL;
}

static void wait_for_signal_post(void) {
  pthread_mutex_lock(&mu);
  stage = 1;
  pthread_cond_broadcast(&cv);
  while (stage != 2) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
}

static void* worker(void* arg) {
  (void)arg;
  errno = 0;
  int r = __disable_threadsignal(1);
  REC("disable", "r=%d errno=%d", r, r ? errno : 0);
  sigset_t now;
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  REC("mask it reports after", "%s", sigismember(&now, SIGUSR1) ? "SIGUSR1 blocked" : "SIGUSR1 not blocked");
  wait_for_signal_post();
  return NULL;
}

// pthread_exit disables delivery before calling thread-specific destructors.
// Keep one in that interval until a signal has been sent to the process.
// The main thread unblocks only after the worker is gone.
static pthread_key_t exit_key;
static int worker_pending, wait_result, wait_error;

static void on_thread_exit(void* arg) {
  (void)arg;
  wait_for_signal_post();

  sigset_t set;
  sigpending(&set);
  worker_pending = sigismember(&set, SIGUSR1);
  // A temporary empty mask must not make an exiting thread eligible.
  sigemptyset(&set);
  struct timespec zero = {0};
  wait_result = pselect(0, NULL, NULL, NULL, &zero, &set);
  wait_error = wait_result < 0 ? errno : 0;
}

static void* exiting_worker(void* arg) {
  if (pthread_setspecific(exit_key, arg)) _exit(2);
  pthread_exit(NULL);
}

int main(void) {
  main_thread = pthread_self();
  signal(SIGUSR1, on_usr1);
  // Only the worker could take SIGUSR1, but for this thread.
  sigset_t usr1;
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  pthread_t w;
  pthread_create(&w, NULL, worker, NULL);
  pthread_mutex_lock(&mu);
  while (stage != 1) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
  // The main thread blocks it while sending: the worker is the only one that could take it.
  pthread_sigmask(SIG_BLOCK, &usr1, NULL);
  kill(getpid(), SIGUSR1);
  usleep(100000);
  REC("while the main thread blocks it", "%s", caught ? (pthread_equal(caught_on, w) ? "the worker took it" : "other") : "pending");
  pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
  for (int i = 0; i < 100 && !caught; ++i) usleep(10000);
  REC("once the main thread takes it", "%s", caught ? (pthread_equal(caught_on, main_thread) ? "the main thread" : "the worker") : "pending");
  pthread_mutex_lock(&mu);
  stage = 2;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  pthread_join(w, NULL);

  caught = 0;
  stage = 0;
  if (pthread_key_create(&exit_key, on_thread_exit) || pthread_create(&w, NULL, exiting_worker, &stage)) return 1;
  pthread_mutex_lock(&mu);
  while (stage != 1) pthread_cond_wait(&cv, &mu);
  pthread_sigmask(SIG_BLOCK, &usr1, NULL);
  kill(getpid(), SIGUSR1);
  stage = 2;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  pthread_join(w, NULL);
  pthread_key_delete(exit_key);
  sigset_t pending;
  sigpending(&pending);
  REC("during exit, pending on worker", "%d", worker_pending);
  REC("during exit, pselect", "r=%d errno=%d", wait_result, wait_error);
  REC("after exit, pending on main", "%d", sigismember(&pending, SIGUSR1));
  pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
  REC("after exit, delivered", "%d on %s", caught,
      caught ? (pthread_equal(caught_on, main_thread) ? "main" : "worker") : "none");
  if (pthread_create(&w, NULL, self_post, NULL) || pthread_join(w, NULL)) return 1;
  ABI_END();
  return 0;
}
