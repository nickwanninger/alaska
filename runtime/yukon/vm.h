/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2026, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2026, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

// The Svalbard VM in libyukon (alaska/vm/Vm.hpp): the fault entries on the Yukon hardware.
//
// YUKON_VM sets the budget and the policy (see Vm.cpp). YUKON_VM_ROUTE selects how faults
// arrive:
//   kbe (default)  the main thread gets handle faults as kernel bypass exceptions
//                  (/dev/kernel-bypass). Other threads get SIGSEGV.
//   sig            every thread gets SIGSEGV.
//
// The KBE trampoline saves the registers that C code can change, calls the VM on the same
// stack, and returns to the access with URET. The access runs again with the new HTE. A
// handle fault inside the trampoline goes to the kernel (salready_handling) and arrives as
// SIGSEGV, which the same VM code handles.
//
// The program can install its own SIGSEGV handler. This library keeps its handler installed:
// it interposes sigaction, records the program's action for SIGSEGV, and calls it for every
// fault that is not a VM fault.
//
// Counters print at the end of the region of interest (yukon_change_roi) as YUKON_VM_* lines;
// the event counters are the changes in the region.

#pragma once

#include <alaska/alaska.hpp>
#include <alaska/alloc/Region.hpp>
#include <alaska/util/Logger.hpp>
#include <alaska/vm/Vm.hpp>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__riscv) || defined(ALASKA_YUKON_NO_HARDWARE)
#error "vm.h needs the Yukon hardware"
#endif

// /dev/kernel-bypass (linux drivers/firesim/kernel-bypass/ioctl.h)
struct yukon_vm_kbe_delegate {
  uint32_t en_flag;
  uint64_t trap_mask;
};
#define YUKON_VM_KBE_INSTALL_TARGET _IOW('F', 0x31, unsigned long)
#define YUKON_VM_KBE_DELEGATE _IOW('F', 0x32, struct yukon_vm_kbe_delegate *)
#define YUKON_VM_CAUSE_HANDLE_FAULT 26


// The HID of a handle fault: stval / utval bits 61:32. Bits 63:62 are the access type.
static inline uint64_t yukon_vm_hid(uint64_t tval) { return (tval << 2) >> 34; }


// Called by the trampoline with utval and its frame, whose first word is ra. Returns nonzero if the
// access can run again.
extern "C" __attribute__((visibility("hidden"), used)) int yukon_vm_kbe_fault(
    uint64_t tval, const uint64_t *frame) {
  if (alaska::vm::countsFaultSites) {
    uint64_t pc;
    asm volatile("csrr %0, 0x841" : "=r"(pc));  // uepc
    alaska::vm::faultAt(pc, frame[0]);
  }
  if (alaska::vm::handleFault(yukon_vm_hid(tval))) {
    return 1;
  }
  alaska::printf("YUKON_VM: KBE at %p is not a VM fault\n", (void *)tval);
  _exit(3);
}


// The KBE trampoline. Frame: ra, t0-t6, a0-a7 (16 words), ft0-ft11, fa0-fa7 (20 words),
// fcsr, padding: 38 words = 304 bytes. sp is 16-byte aligned at every instruction of
// compiled code, so the frame keeps it aligned for the call.
asm(".option push\n"
    ".option norvc\n"
    ".text\n"
    ".align 2\n"
    ".globl yukon_vm_kbe_entry\n"
    ".hidden yukon_vm_kbe_entry\n"
    "yukon_vm_kbe_entry:\n"
    "  addi sp, sp, -304\n"
    "  sd ra, 0(sp)\n"
    "  sd t0, 8(sp)\n"
    "  sd t1, 16(sp)\n"
    "  sd t2, 24(sp)\n"
    "  sd t3, 32(sp)\n"
    "  sd t4, 40(sp)\n"
    "  sd t5, 48(sp)\n"
    "  sd t6, 56(sp)\n"
    "  sd a0, 64(sp)\n"
    "  sd a1, 72(sp)\n"
    "  sd a2, 80(sp)\n"
    "  sd a3, 88(sp)\n"
    "  sd a4, 96(sp)\n"
    "  sd a5, 104(sp)\n"
    "  sd a6, 112(sp)\n"
    "  sd a7, 120(sp)\n"
    "  fsd ft0, 128(sp)\n"
    "  fsd ft1, 136(sp)\n"
    "  fsd ft2, 144(sp)\n"
    "  fsd ft3, 152(sp)\n"
    "  fsd ft4, 160(sp)\n"
    "  fsd ft5, 168(sp)\n"
    "  fsd ft6, 176(sp)\n"
    "  fsd ft7, 184(sp)\n"
    "  fsd ft8, 192(sp)\n"
    "  fsd ft9, 200(sp)\n"
    "  fsd ft10, 208(sp)\n"
    "  fsd ft11, 216(sp)\n"
    "  fsd fa0, 224(sp)\n"
    "  fsd fa1, 232(sp)\n"
    "  fsd fa2, 240(sp)\n"
    "  fsd fa3, 248(sp)\n"
    "  fsd fa4, 256(sp)\n"
    "  fsd fa5, 264(sp)\n"
    "  fsd fa6, 272(sp)\n"
    "  fsd fa7, 280(sp)\n"
    "  frcsr t0\n"
    "  sd t0, 288(sp)\n"
    "  csrr a0, 0x843\n"  // utval
    "  mv a1, sp\n"
    "  call yukon_vm_kbe_fault\n"
    "  ld t0, 288(sp)\n"
    "  fscsr t0\n"
    "  fld ft0, 128(sp)\n"
    "  fld ft1, 136(sp)\n"
    "  fld ft2, 144(sp)\n"
    "  fld ft3, 152(sp)\n"
    "  fld ft4, 160(sp)\n"
    "  fld ft5, 168(sp)\n"
    "  fld ft6, 176(sp)\n"
    "  fld ft7, 184(sp)\n"
    "  fld ft8, 192(sp)\n"
    "  fld ft9, 200(sp)\n"
    "  fld ft10, 208(sp)\n"
    "  fld ft11, 216(sp)\n"
    "  fld fa0, 224(sp)\n"
    "  fld fa1, 232(sp)\n"
    "  fld fa2, 240(sp)\n"
    "  fld fa3, 248(sp)\n"
    "  fld fa4, 256(sp)\n"
    "  fld fa5, 264(sp)\n"
    "  fld fa6, 272(sp)\n"
    "  fld fa7, 280(sp)\n"
    "  ld ra, 0(sp)\n"
    "  ld t0, 8(sp)\n"
    "  ld t1, 16(sp)\n"
    "  ld t2, 24(sp)\n"
    "  ld t3, 32(sp)\n"
    "  ld t4, 40(sp)\n"
    "  ld t5, 48(sp)\n"
    "  ld t6, 56(sp)\n"
    "  ld a0, 64(sp)\n"
    "  ld a1, 72(sp)\n"
    "  ld a2, 80(sp)\n"
    "  ld a3, 88(sp)\n"
    "  ld a4, 96(sp)\n"
    "  ld a5, 104(sp)\n"
    "  ld a6, 112(sp)\n"
    "  ld a7, 120(sp)\n"
    "  addi sp, sp, 304\n"
    "  .word 0x00200073\n"  // uret (the toolchain assembler does not accept the mnemonic)
    ".option pop\n");
extern "C" void yukon_vm_kbe_entry(void);


namespace yukon_vm {

  // The program's SIGSEGV action. The VM handler calls it for faults that are not VM faults.
  static struct sigaction programAction;
  static volatile uint64_t signalFaults = 0;
  static uint64_t signalFaultsAtMark = 0;

  using SigactionFn = int (*)(int, const struct sigaction *, struct sigaction *);
  static SigactionFn realSigaction = nullptr;


  // Returns true if the signal was a VM handle fault and the access can run again.
  static bool fixFromSignal(int sig, siginfo_t *info) {
    if (sig != SIGSEGV || !alaska::vm::active || info->si_code != SEGV_ACCERR) {
      return false;
    }
    if (!alaska::vm::handleFault(yukon_vm_hid((uint64_t)info->si_addr))) {
      return false;
    }
    signalFaults = signalFaults + 1;
    return true;
  }


  static void signalHandler(int sig, siginfo_t *info, void *context) {
    if (fixFromSignal(sig, info)) {
      return;
    }

    // Not a VM fault: give it to the program's action, or to the default action.
    if (programAction.sa_flags & SA_SIGINFO) {
      if (programAction.sa_sigaction) {
        programAction.sa_sigaction(sig, info, context);
        return;
      }
    } else if (programAction.sa_handler != SIG_DFL && programAction.sa_handler != SIG_IGN) {
      programAction.sa_handler(sig);
      return;
    }
    struct sigaction fallback = {};
    fallback.sa_handler = SIG_DFL;
    realSigaction(SIGSEGV, &fallback, nullptr);
  }


  static void installHandler(void) {
    struct sigaction action = {};
    action.sa_sigaction = signalHandler;
    sigemptyset(&action.sa_mask);
    // A fault in the program's handler must reach the program again.
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    realSigaction(SIGSEGV, &action, &programAction);
  }


  static void enableKbe(void) {
    int device = open("/dev/kernel-bypass", O_RDWR);
    if (device < 0 ||
        ioctl(device, YUKON_VM_KBE_INSTALL_TARGET, (unsigned long)yukon_vm_kbe_entry) != 0) {
      alaska::printf("YUKON_VM: /dev/kernel-bypass is not usable\n");
      exit(2);
    }
    struct yukon_vm_kbe_delegate delegate = {1, 1UL << YUKON_VM_CAUSE_HANDLE_FAULT};
    if (ioctl(device, YUKON_VM_KBE_DELEGATE, &delegate) != 0) {
      alaska::printf("YUKON_VM: KBE delegation failed\n");
      exit(2);
    }
  }


  // SIGXCPU prints where the thread that gets it runs: the program counter, the return address
  // and the stack pointer, and on the first call the executable mappings, so that the addresses
  // map to offsets in the binaries. /test/memrun.sh sends it before it kills a run that is
  // too long. Redis installs handlers for SIGUSR1 and SIGUSR2, so the dump cannot use them.
  static void dumpHandler(int, siginfo_t *, void *context) {
    static int calls = 0;
    auto *uc = static_cast<ucontext_t *>(context);
    char line[160];
    int n = snprintf(line, sizeof(line), "YUKON_VM_DUMP pc=%lx ra=%lx sp=%lx tid=%ld\n",
                     (unsigned long)uc->uc_mcontext.__gregs[REG_PC],
                     (unsigned long)uc->uc_mcontext.__gregs[REG_RA],
                     (unsigned long)uc->uc_mcontext.__gregs[REG_SP], (long)gettid());
    write(1, line, n);
    if (calls++ > 0) {
      return;
    }
    int maps = open("/proc/self/maps", O_RDONLY);
    char buffer[4096];
    ssize_t got;
    while (maps >= 0 && (got = read(maps, buffer, sizeof(buffer))) > 0) {
      write(1, buffer, got);
    }
    if (maps >= 0) {
      close(maps);
    }
  }


  static void __attribute__((constructor)) init(void) {
    realSigaction = (SigactionFn)dlsym(RTLD_NEXT, "sigaction");
    struct sigaction dump = {};
    dump.sa_sigaction = dumpHandler;
    sigemptyset(&dump.sa_mask);
    dump.sa_flags = SA_SIGINFO;
    realSigaction(SIGXCPU, &dump, nullptr);
    alaska::vm::init("YUKON_VM");
    if (!alaska::vm::active) {
      return;
    }

    installHandler();
    const char *route = getenv("YUKON_VM_ROUTE");
    if (route == nullptr || strcmp(route, "kbe") == 0) {
      enableKbe();
    } else if (strcmp(route, "sig") != 0) {
      alaska::printf("YUKON_VM_ROUTE must be kbe or sig\n");
      exit(2);
    }
  }


  // Start of the region of interest.
  static void start(void) {
    if (!alaska::vm::active) {
      return;
    }
    alaska::vm::mark();
    signalFaultsAtMark = signalFaults;
  }


  // End of the region of interest.
  static void stop(void) {
    if (!alaska::vm::active) {
      return;
    }
    alaska::vm::printStats("YUKON_VM", true);
    alaska::printf("YUKON_VM_SIGNAL_FAULTS=%lu\n", signalFaults - signalFaultsAtMark);
    const char *route = getenv("YUKON_VM_ROUTE");
    alaska::printf("YUKON_VM_ROUTE=%s\n", route ? route : "kbe");
  }

}  // namespace yukon_vm


// The program's sigaction. SIGSEGV belongs to the VM while it is active: the call records the
// program's action and reports the previous program action.
extern "C" __attribute__((visibility("default"))) int sigaction(int sig,
                                                                const struct sigaction *action,
                                                                struct sigaction *old) {
  if (yukon_vm::realSigaction == nullptr) {
    yukon_vm::realSigaction = (yukon_vm::SigactionFn)dlsym(RTLD_NEXT, "sigaction");
  }
  if (sig != SIGSEGV || !alaska::vm::active) {
    return yukon_vm::realSigaction(sig, action, old);
  }
  if (old) {
    *old = yukon_vm::programAction;
  }
  if (action) {
    yukon_vm::programAction = *action;
  }
  return 0;
}
