// A seccomp filter that ends the process at a thread's next system call (audit/25 S3).
#pragma once

#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

#include <array>
#include <cstddef>

namespace hft::hotpath {

// From here on every system call of this thread but exit_group kills the process.
inline bool forbid_system_calls() {
  std::array<sock_filter, 4> filter{{
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_exit_group, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
  }};
  const sock_fprog program{.len = filter.size(), .filter = filter.data()};
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): prctl's own signature
  return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
         prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
  // NOLINTEND(cppcoreguidelines-pro-type-vararg)
}

}  // namespace hft::hotpath
