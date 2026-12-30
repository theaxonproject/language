/* sched.c - tasks, channels, and waiting.
 *
 * Tasks are green threads: each has its own stack, and all of them run on one
 * operating-system thread. A task switch happens when a task has to wait, and
 * at safepoints when its time slice is over. Waiting for a socket or a point
 * in time parks the task; when no task can run, `poll` sleeps until the first
 * of those events.
 *
 * A native function that has to wait parks the current task and returns
 * NR_BLOCK. When the task wakes up, the interpreter repeats the call, so
 * natives simply check their condition again. */
#include "axon.h"

#include <errno.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#define poll WSAPoll
typedef WSAPOLLFD PollFd;
#else
#include <poll.h>
typedef struct pollfd PollFd;
#endif

int64_t mono_now(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return now.QuadPart / freq.QuadPart * 1000000000 + now.QuadPart % freq.QuadPart * 1000000000 / freq.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
#endif
}

/* ------------------------------------------------------------------ */
/* Lists of waiting tasks                                              */
/* ------------------------------------------------------------------ */

/* An entry is only valid as long as the task is in the same wait: a task may
 * be in several lists at once (`select`), or have been woken by a timeout. */
static bool still_waiting(const Waiter *w) {
    return w->task->state == TASK_WAITING && w->task->wait_token == w->token;
}

void waitlist_add(WaitList *l, Task *t) {
    while (l->head < l->n && !still_waiting(&l->v[l->head])) l->head++;
    if (l->head == l->n) l->head = l->n = 0;
    if (l->n == l->cap) {
        if (l->head > l->cap / 2) {
            memmove(l->v, l->v + l->head, (size_t)(l->n - l->head) * sizeof(Waiter));
            l->n -= l->head;
            l->head = 0;
        } else {
            int n = 0; /* drop outdated entries before growing */
            for (int i = l->head; i < l->n; i++)
                if (still_waiting(&l->v[i])) l->v[n++] = l->v[i];
            l->head = 0;
            l->n = n;
            if (n > l->cap / 2 || !l->cap) {
                l->cap = l->cap ? l->cap * 2 : 4;
                l->v = xrealloc(l->v, (size_t)l->cap * sizeof(Waiter));
            }
        }
    }
    l->v[l->n++] = (Waiter){t, t->wait_token};
}

bool waitlist_wake_one(WaitList *l) {
    while (l->head < l->n) {
        Waiter w = l->v[l->head++];
        if (!still_waiting(&w)) continue;
        task_wake(w.task);
        return true;
    }
    return false;
}

void waitlist_wake_all(WaitList *l) {
    while (waitlist_wake_one(l)) {}
}

static bool waitlist_empty(WaitList *l) {
    while (l->head < l->n && !still_waiting(&l->v[l->head])) l->head++;
    return l->head == l->n;
}

void waitlist_mark(WaitList *l) {
    for (int i = l->head; i < l->n; i++) gc_mark_obj(l->v[i].task);
}

/* ------------------------------------------------------------------ */
/* Tasks                                                               */
/* ------------------------------------------------------------------ */

static void group_release(Group *g) {
    if (--g->refs == 0) free(g);
}

static void make_ready(Task *t) {
    t->state = TASK_READY;
    t->next = NULL;
    if (vm.ready_tail) vm.ready_tail->next = t;
    else vm.ready_head = t;
    vm.ready_tail = t;
}

static Task *next_ready(void) {
    Task *t = vm.ready_head;
    if (!t) return NULL;
    vm.ready_head = t->next;
    if (!vm.ready_head) vm.ready_tail = NULL;
    t->next = NULL;
    return t;
}

Task *task_new(void) {
    int64_t slots = vm.main_task ? 100 : 4000;
    Task *t = gc_new(sizeof(Task), T_TASK);
    t->id = ++vm.next_task_id;
    t->state = TASK_READY;
    t->result = v_unset();
    t->wait_fd = -1;
    t->deadline = -1;
    t->stack = xcalloc((size_t)slots + STACK_SLACK, sizeof(Value));
    t->stack_end = t->stack + slots;
    t->capframes = vm.main_task ? 8 : 64;
    t->frames = xcalloc((size_t)t->capframes, sizeof(Frame));
    t->all_next = vm.tasks;
    if (vm.tasks) vm.tasks->all_prev = t;
    vm.tasks = t;
    gc_account((slots + STACK_SLACK) * (int64_t)sizeof(Value));
    return t;
}

/* Starts a task that calls a function without arguments. */
Task *task_spawn(Value fn) {
    Task *t = task_new();
    t->stack[0] = fn;
    vm_push_frame(t, vm_stub(0), t->stack, t->stack, FR_TASK);
    if (vm.cur->group) {
        t->member = vm.cur->group;
        t->member->live++;
        t->member->refs++;
        t->observed = true;
    }
    make_ready(t);
    return t;
}

static void unlink_task(Task *t) {
    if (t->all_prev) t->all_prev->all_next = t->all_next;
    else if (vm.tasks == t) vm.tasks = t->all_next;
    if (t->all_next) t->all_next->all_prev = t->all_prev;
    t->all_prev = t->all_next = NULL;
}

static void free_stacks(Task *t) {
    free(t->stack);
    free(t->frames);
    free(t->defers);
    t->stack = t->stack_end = NULL;
    t->frames = NULL;
    t->defers = NULL;
    t->nframes = t->capframes = t->ndefers = t->capdefers = 0;
}

typedef struct Text {
    Value v;
    Str *out;
} Text;

static void text_protected(void *arg) {
    Text *t = arg;
    t->out = value_to_str(t->v);
}

/* The text of a value for an error message; displaying it must not fail. */
static Str *safe_text(Value v) {
    Text t = {v, vm.empty};
    vm.nested++;
    vm_protect(text_protected, &t);
    vm.nested--;
    return t.out;
}

static bool failed(const Task *t) { return !t->cancelled && (t->failure || LAYER(t->result) == W_ERR); }

/* Tells about a failure that nobody else will hear of. */
static void report(Task *t) {
    if (t->observed || !failed(t)) return;
    t->observed = true;
    SB b = {0};
    if (t->failure) sb_printf(&b, "axon: a task panicked: %.*s\n%.*s", STRARG(t->failure), STRARG(t->trace));
    else sb_printf(&b, "axon: a task failed: %.*s\n", STRARG(safe_text(v_unwrap(t->result))));
    out_flush();
    out_write(2, b.data, b.len);
    sb_free(&b);
}

/* Records the outcome of the current task and wakes whoever waits for it. The
 * caller must switch to another task afterwards. */
void task_finish(Task *t, Value result, Str *failure) {
    t->result = failure ? v_unset() : result;
    t->failure = failure;
    t->trace = vm.panic_trace;
    t->state = failure ? TASK_FAILED : TASK_DONE;
    t->unwinding = NULL;
    waitlist_wake_all(&t->joiners);
    while (t->group) group_abandon(t);
    Group *g = t->member;
    if (g) {
        t->member = NULL;
        g->live--;
        if (failed(t) && !g->failure) {
            g->failure = failure ? failure : safe_text(v_unwrap(result));
            for (Task *o = vm.tasks; o; o = o->all_next)
                if (o->member == g) task_cancel(o);
        }
        if (g->live == 0 && g->waiter) task_wake(g->waiter);
        group_release(g);
    }
    if (t->detached) report(t);
    /* others stay in the list until somebody looks at the failure */
    if (t->observed || !failed(t)) unlink_task(t);
}

void task_observe(Task *t) {
    t->observed = true;
    unlink_task(t);
}

/* At the end of the program: failures of tasks that nobody joined. */
void task_report_unobserved(void) {
    for (Task *t = vm.tasks; t; t = t->all_next)
        if (t != vm.main_task && t->state >= TASK_DONE) report(t);
}

/* Asks a task to stop: its next wait or turn ends with a panic, so its
 * deferred calls run. */
void task_cancel(Task *t) {
    if (t->state >= TASK_DONE || t->cancelled) return;
    t->cancelled = true;
    if (t->state == TASK_WAITING) task_wake(t);
}

void task_wake(Task *t) {
    if (t->state != TASK_WAITING) return;
    t->wait_token++;
    t->wait_fd = -1;
    t->deadline = -1;
    make_ready(t);
}

void vm_mark_task(Task *t) {
    gc_mark(t->result);
    if (t->failure) gc_mark_obj(t->failure);
    if (t->trace) gc_mark_obj(t->trace);
    if (t->unwinding) gc_mark_obj(t->unwinding);
    waitlist_mark(&t->joiners);
    for (int i = 0; i < t->ndefers; i++) gc_mark(t->defers[i].fn);
    for (Group *g = t->group; g; g = g->parent)
        if (g->failure) gc_mark_obj(g->failure);
    if (!t->stack) return;
    Value *top = t->stack;
    for (int i = 0; i < t->nframes; i++) {
        Frame *fr = &t->frames[i];
        gc_mark_obj(fr->cl);
        if (fr->base + fr->cl->p->nregs > top) top = fr->base + fr->cl->p->nregs;
    }
    for (Value *v = t->stack; v < top; v++) gc_mark(*v);
    /* what lies above is dead: later marking must not follow stale pointers */
    memset(top, 0, (size_t)(t->stack_end + STACK_SLACK - top) * sizeof(Value));
}

void vm_free_task(Task *t) {
    free_stacks(t);
    free(t->joiners.v);
}

void vm_mark_roots(void) {
    /* unfinished tasks stay alive without a handle; `cur` may have finished */
    for (Task *t = vm.tasks; t; t = t->all_next) gc_mark_obj(t);
    gc_mark_obj(vm.main_task);
    if (vm.cur) gc_mark_obj(vm.cur);
    if (vm.panic_msg) gc_mark_obj(vm.panic_msg);
    if (vm.panic_trace) gc_mark_obj(vm.panic_trace);
    gc_mark(vm.pending_fn);
    for (int i = 0; i < vm.pending_nargs; i++) gc_mark(vm.pending_args[i]);
    gc_mark(vm.argv);
    gc_mark(vm.program_args);
    if (vm.program) gc_mark_obj(vm.program);
    module_mark_variables();
}

/* ------------------------------------------------------------------ */
/* Waiting                                                             */
/* ------------------------------------------------------------------ */

/* Parks the current task until a descriptor is ready, a point in time is
 * reached, or somebody wakes it. `timed_out` tells whether it was the clock. */
int task_wait(int64_t fd, int events, int64_t deadline) {
    Task *t = vm.cur;
    if (vm.nested) { /* other tasks cannot run now: wait on the spot */
        if (fd < 0 && deadline < 0) vm_panic("cannot wait for another task in a function that the runtime calls");
        PollFd p = {.fd = 0, .events = 0};
        int n = fd >= 0;
#ifdef _WIN32
        p.fd = (SOCKET)fd;
#else
        p.fd = (int)fd;
#endif
        p.events = (short)((events & WAIT_READ ? POLLIN : 0) | (events & WAIT_WRITE ? POLLOUT : 0));
        for (;;) {
            int64_t left = deadline < 0 ? -1 : (deadline - mono_now() + 999999) / 1000000;
            if (deadline >= 0 && left <= 0) {
                t->timed_out = true;
                return NR_BLOCK;
            }
#ifdef _WIN32
            if (!n) {
                Sleep((DWORD)left);
                continue;
            }
#endif
            if (poll(&p, (unsigned)n, left > 1000000 ? 1000000 : (int)left) > 0) return NR_BLOCK;
        }
    }
    t->state = TASK_WAITING;
    t->wait_token++;
    t->wait_fd = fd;
    t->wait_events = events;
    t->deadline = deadline;
    return NR_BLOCK;
}

static PollFd *poll_set;
static Task **poll_tasks;
static int poll_cap;

/* Wakes tasks whose event has happened. With `sleep` set, waits for the first
 * one; returns false when there is nothing to wait for. */
static bool wait_for_events(bool sleep) {
    int n = 0;
    int64_t first = -1;
    for (Task *t = vm.tasks; t; t = t->all_next) {
        if (t->state != TASK_WAITING) continue;
        if (t->deadline >= 0 && (first < 0 || t->deadline < first)) first = t->deadline;
        if (t->wait_fd < 0) continue;
        if (n == poll_cap) {
            poll_cap = poll_cap ? poll_cap * 2 : 16;
            poll_set = xrealloc(poll_set, (size_t)poll_cap * sizeof *poll_set);
            poll_tasks = xrealloc(poll_tasks, (size_t)poll_cap * sizeof *poll_tasks);
        }
        poll_set[n] = (PollFd){0};
#ifdef _WIN32
        poll_set[n].fd = (SOCKET)t->wait_fd;
#else
        poll_set[n].fd = (int)t->wait_fd;
#endif
        poll_set[n].events = (short)((t->wait_events & WAIT_READ ? POLLIN : 0) | (t->wait_events & WAIT_WRITE ? POLLOUT : 0));
        poll_tasks[n++] = t;
    }
    if (n == 0 && first < 0) return false;
    int timeout = 0;
    if (sleep) {
        timeout = -1;
        if (first >= 0) {
            int64_t left = (first - mono_now() + 999999) / 1000000;
            timeout = left < 0 ? 0 : left > 1000000 ? 1000000 : (int)left;
        }
        out_flush();
    }
    int ready = 0;
#ifdef _WIN32
    if (n == 0) {
        if (timeout) Sleep((DWORD)timeout);
    } else
#endif
        ready = poll(poll_set, (unsigned)n, timeout);
    for (int i = 0; ready > 0 && i < n; i++)
        if (poll_set[i].revents) task_wake(poll_tasks[i]);
    if (first >= 0) {
        int64_t now = mono_now();
        for (Task *t = vm.tasks; t; t = t->all_next) {
            if (t->state != TASK_WAITING || t->deadline < 0 || t->deadline > now) continue;
            t->timed_out = true;
            task_wake(t);
        }
    }
    return true;
}

/* Ctrl-C ends the program like a panic of the main task: its deferred calls
 * run, and `catch_panic` does not stop it. */
void raise_interrupt(void) {
    Task *m = vm.main_task;
    vm.interrupted = 0;
    vm.stopping = true;
    if (vm.cur != m && !vm.nested) {
        if (vm.cur->state == TASK_READY) make_ready(vm.cur);
        if (m->state == TASK_WAITING) task_wake(m);
        Task **link = &vm.ready_head, *last = NULL;
        while (*link != m) {
            last = *link;
            link = &last->next;
        }
        *link = m->next;
        if (vm.ready_tail == m) vm.ready_tail = last;
        m->next = NULL;
        vm.cur = m;
    }
    vm.cur->state = TASK_READY;
    vm_panic("interrupted");
}

static void run_next(Task *t) {
    vm.cur = t;
    if (t->cancelled && !t->unwinding) vm_panic("the task was cancelled");
}

void schedule(void) {
    if (vm.cur->state >= TASK_DONE && vm.cur != vm.main_task) free_stacks(vm.cur);
    for (;;) {
        Task *t = next_ready();
        if (t) {
            run_next(t);
            return;
        }
        if (vm.interrupted) raise_interrupt();
        if (!wait_for_events(true)) {
            vm.cur = vm.main_task;
            vm.main_task->state = TASK_READY;
            vm.main_task->wait_token++;
            vm_panic("deadlock: every task is waiting for another one");
        }
    }
}

void task_yield(void) {
    if (vm.nested) return;
    if (vm.tasks->all_next) wait_for_events(false);
    if (!vm.ready_head) return;
    make_ready(vm.cur);
    run_next(next_ready());
}

/* ------------------------------------------------------------------ */
/* Task groups                                                         */
/* ------------------------------------------------------------------ */

void group_open(Task *t) {
    Group *g = xcalloc(1, sizeof(Group));
    g->parent = t->group;
    g->frame = t->nframes - 1;
    g->refs = 1;
    t->group = g;
}

bool group_close(Task *t) {
    Group *g = t->group;
    if (g->live > 0) {
        g->waiter = t;
        task_wait(-1, 0, -1);
        return false;
    }
    t->group = g->parent;
    Str *failure = g->failure;
    group_release(g);
    if (failure) vm_panic("a task of the group failed: %.*s", STRARG(failure));
    return true;
}

/* The parent leaves because of a panic: stop the children. */
void group_abandon(Task *t) {
    Group *g = t->group;
    t->group = g->parent;
    g->waiter = NULL;
    for (Task *o = vm.tasks; o && g->live; o = o->all_next)
        if (o->member == g) task_cancel(o);
    group_release(g);
}

/* ------------------------------------------------------------------ */
/* Channels                                                            */
/* ------------------------------------------------------------------ */

Chan *chan_new(int64_t cap) {
    Chan *c = gc_new(sizeof(Chan), T_CHAN);
    c->cap = cap;
    return c;
}

static void chan_push(Chan *c, Value v) {
    if (c->len == c->qcap) {
        int64_t cap = c->qcap ? c->qcap * 2 : 4;
        Value *q = xmalloc((size_t)cap * sizeof(Value));
        for (int64_t i = 0; i < c->len; i++) q[i] = c->q[(c->head + i) % c->qcap];
        free(c->q);
        gc_account((cap - c->qcap) * (int64_t)sizeof(Value));
        c->q = q;
        c->qcap = cap;
        c->head = 0;
    }
    c->q[(c->head + c->len++) % c->qcap] = v;
}

/* False when there is no room. A channel without buffer passes a value on
 * only when somebody is already waiting for it. */
bool chan_send(Chan *c, Value v) {
    if (c->closed) vm_panic("cannot send on a closed channel");
    if (c->len >= c->cap && waitlist_empty(&c->recvq)) return false;
    chan_push(c, v);
    waitlist_wake_one(&c->recvq);
    return true;
}

int chan_recv(Chan *c, Value *out) {
    if (!c->len) return c->closed ? -1 : 0;
    *out = c->q[c->head];
    c->q[c->head] = v_unset();
    c->head = (c->head + 1) % c->qcap;
    c->len--;
    waitlist_wake_one(&c->sendq);
    return 1;
}

void chan_close(Chan *c) {
    c->closed = true;
    waitlist_wake_all(&c->recvq);
    waitlist_wake_all(&c->sendq);
}

/* Registers interest in a channel after task_wait has begun. */
static void wait_to_receive(Chan *c) {
    waitlist_add(&c->recvq, vm.cur);
    if (c->cap == 0) waitlist_wake_one(&c->sendq); /* a sender can proceed now */
}

int chan_receive(Chan *c, Value *out) {
    if (chan_recv(c, out) > 0) return NR_OK;
    task_wait(-1, 0, -1);
    wait_to_receive(c);
    return NR_BLOCK;
}

/* Tries the operations of a `select`, each of which has three slots: kind,
 * object, value. The kinds are 0 = recv, 1 = send, 2 = timeout, 3 = a timeout
 * whose deadline has been computed, 4 = next (which accepts a closed channel).
 * Returns the index of the one that went through, `n` for "none of them", or
 * -1 when the task has been parked and has to try again. */
int chan_select(Value *ops, int n, Value *out, bool otherwise) {
    static unsigned turn; /* do not always prefer the first operation */
    int64_t deadline = -1;
    bool open = false;
    vm.cur->timed_out = false;
    turn++;
    for (int k = 0; k < n; k++) {
        int i = (int)((turn + (unsigned)k) % (unsigned)n);
        Value *op = ops + 3 * i;
        if ((op[0].i < 2 || op[0].i == 4) && op[1].tag != T_CHAN)
            vm_panic("`select` needs channels, not a value of type %.*s", STRARG(type_name_of(op[1])));
        if (op[0].i == 0) {
            int got = chan_recv(op[1].chan, out);
            if (got > 0) return i;
            if (got == 0) open = true;
        } else if (op[0].i == 4) {
            int got = chan_recv(op[1].chan, out);
            if (got > 0) *out = v_some(*out);
            if (got < 0) *out = v_none();
            if (got) return i;
            open = true;
        } else if (op[0].i == 1) {
            if (chan_send(op[1].chan, op[2])) return i;
            open = true;
        } else if (op[0].i == 2) {
            if (!IS_INT(op[1]) && !IS_FLOAT(op[1])) vm_panic("a timeout must be a number of milliseconds");
            double ns = (IS_FLOAT(op[1]) ? op[1].f : (double)op[1].i) * 1e6;
            op[0].i = 3;
            op[1] = v_int(mono_now() + (ns < 0 ? 0 : ns < 4e18 ? (int64_t)ns : INT64_MAX / 2));
        }
    }
    if (otherwise) return n;
    for (int i = 0; i < n; i++) {
        if (ops[3 * i].i != 3) continue;
        if (ops[3 * i + 1].i <= mono_now()) return i;
        if (deadline < 0 || ops[3 * i + 1].i < deadline) deadline = ops[3 * i + 1].i;
    }
    if (!open && deadline < 0) vm_panic("every channel of the `select` is closed");
    task_wait(-1, 0, deadline);
    for (int i = 0; i < n; i++) {
        if (ops[3 * i].i == 0 || ops[3 * i].i == 4) wait_to_receive(ops[3 * i + 1].chan);
        else if (ops[3 * i].i == 1) waitlist_add(&ops[3 * i + 1].chan->sendq, vm.cur);
    }
    return -1;
}
