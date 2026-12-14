// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Telosnex. VM wrapper for restore.inc (NOTICE.md).
// VM-only environment for the pinned AOSP Checkpoint.cpp recovery routine.
#include <bits/stdc++.h>
#include <fcntl.h>
#include <unistd.h>

struct Status {
    int rc = 0;
    bool isOk() const { return rc == 0; }
    static Status ok() { return {}; }
};
Status error(int code, const std::string& message) {
    std::cerr << message << std::endl;
    return {code};
}
Status error(const std::string& message) { return error(1, message); }
namespace base {
struct unique_fd {
    int fd;
    explicit unique_fd(int n) : fd(n) {}
    ~unique_fd() { if (fd >= 0) close(fd); }
    operator int() const { return fd; }
};
}
[[noreturn]] void cutPower() {
    std::cout << "CUT restore" << std::endl;
    for (;;) pause();
}
[[noreturn]] void ioFailure() {
    perror("restore");
    _exit(EIO);
}
// Count recovery I/O for timing reports (F01). Only the restore code sees
// these wrappers.
unsigned long restoreWrites = 0;
unsigned long restoreFlushes = 0;
ssize_t countedWrite(int fd, const void* data, size_t size) {
    ++restoreWrites;
    return write(fd, data, size);
}
int countedFsync(int fd) {
    ++restoreFlushes;
    return fsync(fd);
}
#define write countedWrite
#define fsync countedFsync
#include "restore.inc"
#undef write
#undef fsync

int main(int argc, char** argv) {
    // argv: LIMIT JOURNAL (H01: the journal is required, as in bow-recover).
    if (getppid() != 1 || argc != 3) return EINVAL;
    const int limit = std::stoi(argv[1]);
    const int rc = cp_restoreCheckpointJ("/dev/mapper/probe", limit, argv[2]).rc;
    if (limit > 0 && rc == EAGAIN) cutPower();
    std::cerr << "RESTORE writes=" << restoreWrites << " flushes=" << restoreFlushes
              << " rc=" << rc << std::endl;
    return rc;
}
