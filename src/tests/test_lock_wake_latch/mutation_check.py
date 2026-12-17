#!/usr/bin/env python3
"""Mutation check for test_lock_wake_latch (tasks #90, #92).

Applies one small bug at a time to the scheduler block/unblock bodies or to the
lock code, builds test_lock_wake_latch against the mutated source, and reports
whether the test notices (KILLED) or not (SURVIVED). A change to the wake-latch
or grant-latch logic should keep every mutant killed; a SURVIVED line means the
test has a blind spot and needs a scenario, not that the mutant is acceptable.

  python3 src/tests/test_lock_wake_latch/mutation_check.py     (from the repo root, in the dev shell)

Needs HOST_CXX (set by shell.nix). Each mutant replaces one exact anchor text
once; an anchor that no longer matches prints ANCHOR COUNT and must be updated
with the source it mutates. Mutants are applied only to a private copy of
src/kernel/src and src/shared in a fresh temporary directory, so the checkout is
never written, and an interrupt (SIGTERM included) cannot leave a mutated source
behind. Each run gets its own output binary in that directory. Exit status is 1
if any mutant survived or a build or anchor failed. It takes under a minute.
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile

Root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
U = "src/kernel/src/scheduler_unblock.inc"
M = "src/kernel/src/sync/kmutex.cpp"
B = "src/kernel/src/scheduler_block.inc"
R = "src/kernel/src/sync/krwlock.cpp"
S = "src/kernel/src/sync/ksemaphore.cpp"
RunSeconds = 20

# name: (file, exact anchor text, replacement)
mutants={
 'M1 general ready clears both latches':(U,'''    else
        __atomic_store_n(&proc->pendingWakeup, 0, __ATOMIC_RELEASE);''','''    else {
        __atomic_store_n(&proc->pendingWakeup, 0, __ATOMIC_RELEASE);__atomic_store_n(&proc->syncGrantWakeup, 0, __ATOMIC_RELEASE);}'''),
 'M2 grant ready also clears pendingWakeup':(U,'''    if (kind == WakeKind::LockGrant)
        __atomic_store_n(&proc->syncGrantWakeup, 0, __ATOMIC_RELEASE);''','''    if (kind == WakeKind::LockGrant) {
        __atomic_store_n(&proc->syncGrantWakeup, 0, __ATOMIC_RELEASE);__atomic_store_n(&proc->pendingWakeup, 0, __ATOMIC_RELEASE);}'''),
 'M3 deferred wake never a grant':(U,'''            if (grantWake && !generalWake && !timerWake)
                kind = WakeKind::LockGrant;''',''),
 'M4 deferred wake a grant whenever grant latch set':(U,'if (grantWake && !generalWake && !timerWake)','if (grantWake)'),
 'M5 grant unblock latches pendingWakeup when running':(U,'''        if (kind == WakeKind::General &&
            (proc->state == ProcessState::Running ||
             proc->state == ProcessState::Ready))''','''        if ((proc->state == ProcessState::Running ||
             proc->state == ProcessState::Ready))'''),
 'M6 deferred grant latches pendingWakeup':(U,'''            if (kind == WakeKind::General)
                __atomic_store_n(&proc->pendingWakeup, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&proc->wakeAfterSwitch, true''','''            __atomic_store_n(&proc->pendingWakeup, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&proc->wakeAfterSwitch, true'''),
 'M7 kmutex ignores leftover grant latch':(M,'if (__atomic_exchange_n(&self->syncGrantWakeup, 0, __ATOMIC_ACQ_REL)) outerWake = true;','__atomic_store_n(&self->syncGrantWakeup, 0, __ATOMIC_RELEASE);'),
 'M8 kmutex never clears grant latch':(M,'if (__atomic_exchange_n(&self->syncGrantWakeup, 0, __ATOMIC_ACQ_REL)) outerWake = true;',''),
 'M9 block does not honour grant latch':(B,'if (__atomic_load_n(&proc->syncGrantWakeup, __ATOMIC_ACQUIRE))','if (false && __atomic_load_n(&proc->syncGrantWakeup, __ATOMIC_ACQUIRE))'),
 'M10 block grant skip also clears pendingWakeup':(B,'''        __atomic_store_n(&proc->syncGrantWakeup, 0, __ATOMIC_RELEASE);
        SchedTrace(proc, STR_BLOCK_SKIP);''','''        __atomic_store_n(&proc->syncGrantWakeup, 0, __ATOMIC_RELEASE);__atomic_store_n(&proc->pendingWakeup, 0, __ATOMIC_RELEASE);
        SchedTrace(proc, STR_BLOCK_SKIP);'''),

 'R1 read unlock writer grant via pendingWakeup':(R,'''        __atomic_store_n(&writer->syncGrantWakeup, 1, __ATOMIC_RELEASE);
        RwGuardRelease(rw, flags);
        SchedulerUnblockGrant(writer);
        ProcessUnref(writer);
        if (self) SchedulerKernelRegionLeave(self);
        return;
    }

    RwGuardRelease(rw, flags);''','''        __atomic_store_n(&writer->pendingWakeup, 1, __ATOMIC_RELEASE);
        RwGuardRelease(rw, flags);
        SchedulerUnblock(writer);
        ProcessUnref(writer);
        if (self) SchedulerKernelRegionLeave(self);
        return;
    }

    RwGuardRelease(rw, flags);'''),
 'R2 read unlock writer grant sets no grant latch':(R,'''        __atomic_store_n(&writer->syncGrantWakeup, 1, __ATOMIC_RELEASE);
        RwGuardRelease(rw, flags);
        SchedulerUnblockGrant(writer);
        ProcessUnref(writer);
        if (self) SchedulerKernelRegionLeave(self);
        return;
    }

    RwGuardRelease(rw, flags);''','''        RwGuardRelease(rw, flags);
        SchedulerUnblockGrant(writer);
        ProcessUnref(writer);
        if (self) SchedulerKernelRegionLeave(self);
        return;
    }

    RwGuardRelease(rw, flags);'''),
 'S1 ksemaphore never clears grant latch':(S,'if (__atomic_exchange_n(&self->syncGrantWakeup, 0, __ATOMIC_ACQ_REL)) outerWake = true;',''),
 'S2 ksemaphore ignores leftover grant latch':(S,'if (__atomic_exchange_n(&self->syncGrantWakeup, 0, __ATOMIC_ACQ_REL)) outerWake = true;','__atomic_store_n(&self->syncGrantWakeup, 0, __ATOMIC_RELEASE);'),
 'S3 ksemaphore grants via pendingWakeup':(S,'__atomic_store_n(&waiter->syncGrantWakeup, 1, __ATOMIC_RELEASE);','__atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);'),
}


def build_and_run(work, output, kernel):
    command = os.environ["HOST_CXX"].split() + [
        "-std=gnu++17", "-O2", "-Wall", "-Wextra", "-Werror", "-UNDEBUG", "-DBROOK_HOST_TEST",
        "-iquote" + Root + "/src/tests/test_lock_wake_latch/shim", "-iquote" + kernel,
        Root + "/src/tests/test_lock_wake_latch/main.cpp", kernel + "/sync/kmutex.cpp",
        kernel + "/sync/krwlock.cpp", kernel + "/sync/ksemaphore.cpp", "-o", output]
    built = subprocess.run(command, capture_output=True, text=True)
    if built.returncode:
        return None, "BUILD ERROR " + built.stderr[:150]
    try:
        run = subprocess.run([output], capture_output=True, text=True, timeout=RunSeconds)
    except subprocess.TimeoutExpired:
        return True, "hang"
    text = run.stdout + run.stderr
    failures = sum(1 for line in text.splitlines() if line.startswith("FAIL"))
    forever = " (waiter sleeps forever)" if "forever" in text else ""
    return run.returncode != 0, "rc=%d FAIL=%d%s" % (run.returncode, failures, forever)


def main():
    # SIGTERM raises SystemExit so the finally block below still removes the copy.
    signal.signal(signal.SIGTERM, lambda signum, frame: sys.exit(128 + signum))
    work = tempfile.mkdtemp(prefix="brook-lock-wake-latch-")
    try:
        shutil.copytree(os.path.join(Root, "src/kernel/src"), os.path.join(work, "src/kernel/src"))
        shutil.copytree(os.path.join(Root, "src/shared"), os.path.join(work, "src/shared"))
        return run_mutants(work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run_mutants(work):
    kernel = os.path.join(work, "src/kernel/src")
    survived = False
    runs = 0

    def output():
        nonlocal runs
        runs += 1
        return os.path.join(work, "mutant-%d" % runs)

    baseline_killed, detail = build_and_run(work, output(), kernel)
    if baseline_killed is not False:
        print("the unmutated test must pass first: " + detail)
        return 1
    for name, (relative, old, new) in mutants.items():
        path = os.path.join(work, relative)
        original = open(path).read()
        if original.count(old) != 1:
            print(name, "ANCHOR COUNT", original.count(old))
            survived = True
            continue
        try:
            open(path, "w").write(original.replace(old, new))
            killed, detail = build_and_run(work, output(), kernel)
        finally:
            open(path, "w").write(original)
        survived = survived or killed is not True
        print(name, "|", {True: "KILLED", False: "SURVIVED", None: "ERROR"}[killed], detail)
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
