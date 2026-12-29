#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

#ifdef SCHED_MLFQ
#define SCHED_POLICY_NAME "MLFQ"
#define MLFQ_NQUEUES 3
#define MLFQ_BOOST_INTERVAL 100

static const int mlfq_quantum[MLFQ_NQUEUES] = {5, 10, 15};

struct mlfq_queue {
  struct proc *head;
  struct proc *tail;
  int count;
};

struct boost_rec {
  int pid;
  short old_q;
  short old_used;
};

static struct spinlock mlfq_lock;
static struct mlfq_queue mlfq_q[MLFQ_NQUEUES];
static uint mlfq_last_boost = 0;
static struct proc *mlfq_boost_tmp[NPROC];
#else
#define SCHED_POLICY_NAME "RR"
#endif

// Lectura segura de ticks respetando si tickslock ya esta tomado por esta CPU.
static uint
read_ticks_safe(void)
{
  uint t;
  push_off();
  if (holding(&tickslock)) {
    t = ticks;
    pop_off();
    return t;
  }
  pop_off();
  acquire(&tickslock);
  t = ticks;
  release(&tickslock);
  return t;
}

#if TRACE
#ifdef SCHED_MLFQ
static const char *
qname(int q)
{
  if (q == 0)
    return "Q0";
  if (q == 1)
    return "Q1";
  if (q == 2)
    return "Q2";
  return "NA";
}
#endif

static void
trace_event(uint t, int pid, const char *event, const char *from,
            const char *to, int used, const char *reason)
{
  printk("tick=%u policy=%s pid=%d event=%s from=%s to=%s used=%d reason=%s\n",
         t, SCHED_POLICY_NAME, pid, event, from, to, used, reason);
}
#endif

#ifdef SCHED_MLFQ
static void
mlfq_push_back_locked(struct proc *p)
{
  if (p->in_queue)
    panic("mlfq_push_back: already in queue");
  if (p->queue < 0 || p->queue >= MLFQ_NQUEUES)
    panic("mlfq_push_back: invalid queue");

  struct mlfq_queue *q = &mlfq_q[p->queue];
  p->qnext = 0;
  p->in_queue = 1;
  if (q->tail == 0) {
    q->head = p;
    q->tail = p;
  } else {
    q->tail->qnext = p;
    q->tail = p;
  }
  q->count++;
}

static void
mlfq_push_front_locked(struct proc *p)
{
  if (p->in_queue)
    panic("mlfq_push_front: already in queue");
  if (p->queue < 0 || p->queue >= MLFQ_NQUEUES)
    panic("mlfq_push_front: invalid queue");

  struct mlfq_queue *q = &mlfq_q[p->queue];
  p->qnext = q->head;
  p->in_queue = 1;
  q->head = p;
  if (q->tail == 0) {
    q->tail = p;
  }
  q->count++;
}

static struct proc *
mlfq_pop_front_locked(int level)
{
  struct mlfq_queue *q = &mlfq_q[level];
  struct proc *p = q->head;
  if (p == 0)
    return 0;

  q->head = p->qnext;
  if (q->head == 0)
    q->tail = 0;
  p->qnext = 0;
  p->in_queue = 0;
  q->count--;
  return p;
}

static struct proc *
mlfq_pop_highest_locked(void)
{
  for (int i = 0; i < MLFQ_NQUEUES; i++) {
    if (mlfq_q[i].head != 0)
      return mlfq_pop_front_locked(i);
  }
  return 0;
}

static int
mlfq_has_higher_locked(int level)
{
  for (int i = 0; i < level; i++) {
    if (mlfq_q[i].head != 0)
      return 1;
  }
  return 0;
}

// Reconstruye Q0 concatenando las antiguas Q0, Q1 y Q2 en orden relativo.
// Los procesos SLEEPING no estan en las colas y no se modifican.
static int
mlfq_boost_queues_locked(struct boost_rec *log)
{
  int n = 0;
  for (int level = 0; level < MLFQ_NQUEUES; level++) {
    struct proc *p;
    while ((p = mlfq_pop_front_locked(level)) != 0) {
      mlfq_boost_tmp[n] = p;
      if (log) {
        log[n].pid = p->pid;
        log[n].old_q = (short)p->queue;
        log[n].old_used = (short)p->ticks_used;
      }
      n++;
    }
  }

  for (int i = 0; i < n; i++) {
    struct proc *p = mlfq_boost_tmp[i];
    p->queue = 0;
    p->ticks_used = 0;
    mlfq_push_back_locked(p);
  }
  return n;
}
#endif

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHED_MLFQ
  initlock(&mlfq_lock, "mlfq");
  for (int i = 0; i < MLFQ_NQUEUES; i++) {
    mlfq_q[i].head = 0;
    mlfq_q[i].tail = 0;
    mlfq_q[i].count = 0;
  }
  mlfq_last_boost = 0;
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  p->t_creacion = 0;
  p->t_terminacion = 0;
#ifdef SCHED_MLFQ
  p->queue = 0;
  p->ticks_used = 0;
  p->qnext = 0;
  p->in_queue = 0;
#endif

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->t_creacion = 0;
  p->t_terminacion = 0;
#ifdef SCHED_MLFQ
  p->queue = 0;
  p->ticks_used = 0;
  p->qnext = 0;
  p->in_queue = 0;
#endif
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  uint t = ticks; // main() inicializa antes de habilitar temporizador
  p->t_creacion = t;
  p->state = RUNNABLE;
#ifdef SCHED_MLFQ
  acquire(&mlfq_lock);
  p->queue = 0;
  p->ticks_used = 0;
  mlfq_push_back_locked(p);
  release(&mlfq_lock);
#endif
  int pid = p->pid;

  release(&p->lock);

#if TRACE
#ifdef SCHED_MLFQ
  trace_event(t, pid, "CREATE", "NA", "Q0", 0, "INIT");
#else
  trace_event(t, pid, "CREATE", "NA", "NA", 0, "INIT");
#endif
#else
  (void)pid;
#endif
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  uint t = read_ticks_safe();
  acquire(&np->lock);
  np->t_creacion = t;
  np->state = RUNNABLE;
#ifdef SCHED_MLFQ
  acquire(&mlfq_lock);
  np->queue = 0;
  np->ticks_used = 0;
  mlfq_push_back_locked(np);
  release(&mlfq_lock);
#endif
  release(&np->lock);

#if TRACE
#ifdef SCHED_MLFQ
  trace_event(t, pid, "CREATE", "NA", "Q0", 0, "FORK");
#else
  trace_event(t, pid, "CREATE", "NA", "NA", 0, "FORK");
#endif
#endif

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  uint t = read_ticks_safe();
  p->t_terminacion = t;
  uint tiempo_sistema = p->t_terminacion - p->t_creacion;
#if TRACE
#ifdef SCHED_MLFQ
  trace_event(t, p->pid, "EXIT", qname(p->queue), "NA", p->ticks_used, "EXIT");
#else
  trace_event(t, p->pid, "EXIT", "NA", "NA", 0, "EXIT");
#endif
#endif
  printk("SUMMARY policy=%s pid=%d name=%s t_creacion=%u t_terminacion=%u tiempo_sistema=%u\n",
         SCHED_POLICY_NAME, p->pid, p->name, p->t_creacion, p->t_terminacion,
         tiempo_sistema);

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
#ifdef SCHED_MLFQ
    acquire(&mlfq_lock);
    p = mlfq_pop_highest_locked();
    release(&mlfq_lock);

    if (p != 0) {
#if TRACE
      uint t = read_ticks_safe();
#endif
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        p->state = RUNNING;
        c->proc = p;
#if TRACE
        trace_event(t, p->pid, "DISPATCH", qname(p->queue), qname(p->queue),
                    p->ticks_used, "SCHEDULE");
#endif
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
#else
    for (p = proc; p < &proc[NPROC]; p++) {
#if TRACE
      uint t = read_ticks_safe();
#endif
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        p->state = RUNNING;
        c->proc = p;
#if TRACE
        trace_event(t, p->pid, "DISPATCH", "NA", "NA", 0, "SCHEDULE");
#endif
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
#endif
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

#ifdef SCHED_MLFQ
// Manejador de tick de temporizador para MLFQ.
// Aplica contabilizacion, boost cada 100 ticks, descenso/rotacion y desalojo.
void
mlfq_tick(void)
{
  uint now = read_ticks_safe();
  struct proc *p = myproc();

  if (p == 0) {
#if TRACE
    struct boost_rec boost_log[NPROC];
    int n_boosted = 0;
#endif
    int did_boost = 0;

    acquire(&mlfq_lock);
    if (now >= mlfq_last_boost + MLFQ_BOOST_INTERVAL) {
      while (now >= mlfq_last_boost + MLFQ_BOOST_INTERVAL)
        mlfq_last_boost += MLFQ_BOOST_INTERVAL;
      did_boost = 1;
#if TRACE
      n_boosted = mlfq_boost_queues_locked(boost_log);
#else
      mlfq_boost_queues_locked(0);
#endif
    }
    release(&mlfq_lock);

#if TRACE
    if (did_boost && n_boosted > 0) {
      for (int i = 0; i < n_boosted; i++) {
        trace_event(now, boost_log[i].pid, "BOOST",
                    qname(boost_log[i].old_q), "Q0",
                    boost_log[i].old_used, "BOOST_READY");
      }
    }
#else
    (void)did_boost;
#endif
    return;
  }

  acquire(&p->lock);
  if (p->state != RUNNING) {
    release(&p->lock);
    return;
  }

#if TRACE
  struct boost_rec boost_log[NPROC];
  int n_boosted = 0;
#endif
  int action = 0; // 0=continue, 1=boost, 2=demote, 3=rotate_q2, 4=preempt
  int old_q = 0;
  int new_q = 0;
  int old_used = 0;

  acquire(&mlfq_lock);
  // 1. Contabilizar primero el tick de CPU consumido por el proceso actual.
  p->ticks_used++;
  old_q = p->queue;
  old_used = p->ticks_used;

  // 2. Recuperacion global cada 100 ticks (precedencia sobre vencimiento de quantum).
  if (now >= mlfq_last_boost + MLFQ_BOOST_INTERVAL) {
    while (now >= mlfq_last_boost + MLFQ_BOOST_INTERVAL)
      mlfq_last_boost += MLFQ_BOOST_INTERVAL;
#if TRACE
    n_boosted = mlfq_boost_queues_locked(boost_log);
#else
    mlfq_boost_queues_locked(0);
#endif
    p->queue = 0;
    p->ticks_used = 0;
    new_q = 0;
    mlfq_push_back_locked(p);
    p->state = RUNNABLE;
    action = 1;
  } else if (p->ticks_used >= mlfq_quantum[p->queue]) {
    // 3. Agotamiento de quantum: descenso Q0->Q1, Q1->Q2 o rotacion en Q2.
    if (p->queue < MLFQ_NQUEUES - 1) {
      p->queue++;
      action = 2;
    } else {
      action = 3;
    }
    p->ticks_used = 0;
    new_q = p->queue;
    mlfq_push_back_locked(p);
    p->state = RUNNABLE;
  } else if (mlfq_has_higher_locked(p->queue)) {
    // 4. Desalojo por mayor prioridad: conserva datos y vuelve al FRENTE de su cola.
    new_q = p->queue;
    mlfq_push_front_locked(p);
    p->state = RUNNABLE;
    action = 4;
  }
  release(&mlfq_lock);

#if TRACE
  if (action == 1) {
    for (int i = 0; i < n_boosted; i++) {
      trace_event(now, boost_log[i].pid, "BOOST",
                  qname(boost_log[i].old_q), "Q0",
                  boost_log[i].old_used, "BOOST_READY");
    }
    trace_event(now, p->pid, "BOOST", qname(old_q), "Q0", old_used, "BOOST_RUN");
    trace_event(now, p->pid, "OUT", qname(old_q), "Q0", old_used, "BOOST");
  } else if (action == 2) {
    trace_event(now, p->pid, "DEMOTE", qname(old_q), qname(new_q), old_used,
                "QUANTUM");
  } else if (action == 3) {
    trace_event(now, p->pid, "OUT", qname(old_q), qname(new_q), old_used,
                "QUANTUM");
  } else if (action == 4) {
    trace_event(now, p->pid, "OUT", qname(old_q), qname(new_q), old_used,
                "PREEMPT");
  }
#else
  (void)old_q;
  (void)new_q;
  (void)old_used;
#endif

  if (action != 0) {
    sched();
  }
  release(&p->lock);
}
#endif

// Give up the CPU for one scheduling round.
void
yield(void)
{
#if TRACE
  uint t = read_ticks_safe();
#endif
  struct proc *p = myproc();
  acquire(&p->lock);
#ifdef SCHED_MLFQ
  acquire(&mlfq_lock);
  mlfq_push_back_locked(p);
#if TRACE
  int q = p->queue;
  int u = p->ticks_used;
#endif
  release(&mlfq_lock);
  p->state = RUNNABLE;
#if TRACE
  trace_event(t, p->pid, "OUT", qname(q), qname(q), u, "YIELD");
#endif
#else
  p->state = RUNNABLE;
#if TRACE
  trace_event(t, p->pid, "OUT", "NA", "NA", 0, "TIMER");
#endif
#endif
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();
#if TRACE
  uint t = read_ticks_safe();
#endif

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
#if TRACE
#ifdef SCHED_MLFQ
    trace_event(t, p->pid, "BLOCK", qname(p->queue), qname(p->queue),
                p->ticks_used, "SLEEP");
#else
    trace_event(t, p->pid, "BLOCK", "NA", "NA", 0, "SLEEP");
#endif
#endif
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;
#if TRACE
  uint t = read_ticks_safe();
#endif

  for (p = proc; p < &proc[NPROC]; p++) {
    int woke = 0;
#if TRACE
    int pid = 0;
#ifdef SCHED_MLFQ
    int q = 0;
    int u = 0;
#endif
#endif
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNABLE.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
        woke = 1;
#if TRACE
        pid = p->pid;
#endif
#ifdef SCHED_MLFQ
        acquire(&mlfq_lock);
        mlfq_push_back_locked(p);
#if TRACE
        q = p->queue;
        u = p->ticks_used;
#endif
        release(&mlfq_lock);
#endif
      }
    }
    release(&p->lock);
#if TRACE
    if (woke) {
#ifdef SCHED_MLFQ
      trace_event(t, pid, "WAKEUP", qname(q), qname(q), u, "WAKEUP");
#else
      trace_event(t, pid, "WAKEUP", "NA", "NA", 0, "WAKEUP");
#endif
    }
#else
    (void)woke;
#endif
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;
#if TRACE
  uint t = read_ticks_safe();
#endif

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    int woke = 0;
#if TRACE
#ifdef SCHED_MLFQ
    int q = 0;
    int u = 0;
#endif
#endif
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
        woke = 1;
#ifdef SCHED_MLFQ
        acquire(&mlfq_lock);
        mlfq_push_back_locked(p);
#if TRACE
        q = p->queue;
        u = p->ticks_used;
#endif
        release(&mlfq_lock);
#endif
      }
      release(&p->lock);
#if TRACE
      if (woke) {
#ifdef SCHED_MLFQ
        trace_event(t, pid, "WAKEUP", qname(q), qname(q), u, "KILL");
#else
        trace_event(t, pid, "WAKEUP", "NA", "NA", 0, "KILL");
#endif
      }
#else
      (void)woke;
#endif
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
#ifdef SCHED_MLFQ
    printk("%d %s %s Q%d used=%d", p->pid, state, p->name, p->queue, p->ticks_used);
#else
    printk("%d %s %s", p->pid, state, p->name);
#endif
    printk("\n");
  }
}
