// SPDX-License-Identifier: Apache-2.0
// Canonical source of bow-recover for both the initramfs package and the VM.
//
// src/restore.inc is a modified extract of Android's
// platform/system/vold/Checkpoint.cpp (cp_restoreCheckpoint and helpers):
//
//   Copyright (C) 2018 The Android Open Source Project
//   Licensed under the Apache License, Version 2.0. See
//   /usr/share/common-licenses/Apache-2.0.
//
// Telosnex changed the extract (validation, durable replay) in 2026. The
// change history is in https://github.com/Telosnex/dm-bow. This wrapper is also
// Apache-2.0.
//
// Usage: bow-recover --version | --plan DEV
//        bow-recover --journal PATH DEV
//        bow-recover --journal PATH --finish-block0|--finish-commit SECTOR DIGEST DEV
// DEV is the unmounted, decrypted lower block device, without a dm-bow table.
// Boot policy (not this program) determines which generation to recover.
// Exit codes: 0 success; 5 I/O; 12 exhausted memory; 16 device busy;
// 19 not a block device; 22 invalid or absent log; 24 unsafe final stage;
// 25 wrong digest; 26 unusable journal; 64 usage.
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <map>
#include <new>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef TELOSNEX_CHECKPOINT_ID
#define TELOSNEX_CHECKPOINT_ID "unknown"
#endif

namespace {
struct Status {
    int rc = 0;
    bool isOk() const { return rc == 0; }
    static Status ok() { return {}; }
};
Status error(int code, const std::string& message) {
    std::cerr << "bow-recover: " << message << std::endl;
    return {code == 0 ? EINVAL : code};
}
Status error(const std::string& message) { return error(errno ? errno : EINVAL, message); }
namespace base {
struct unique_fd {
    int fd;
    explicit unique_fd(int n) : fd(n) {}
    unique_fd(const unique_fd&) = delete;
    unique_fd& operator=(const unique_fd&) = delete;
    ~unique_fd() {
        if (fd >= 0) close(fd);
    }
    operator int() const { return fd; }
};
}  // namespace base
// A failed write, seek or flush during replay: stop at once. The partial
// marker on the device lets the next boot resume.
[[noreturn]] void ioFailure() {
    perror("bow-recover: replay");
    _exit(EIO);
}
}  // namespace

#include "restore.inc"

// Open the device with an exclusive guard (see below) and check it is a block device.
// Returns the guard fd, or -(exit code) on failure.
int openGuard(const char* path, int flags) {
    const int guard = open(path, flags | O_EXCL | O_CLOEXEC);
    if (guard < 0) {
        const int e = errno;
        std::cerr << "bow-recover: " << path << ": " << std::strerror(e) << std::endl;
        return -(e == EBUSY ? 16 : (e == ENOENT || e == ENOTBLK ? 19 : 22));
    }
    struct stat st;
    if (fstat(guard, &st) != 0 || !S_ISBLK(st.st_mode)) {
        std::cerr << "bow-recover: " << path << ": not a block device" << std::endl;
        close(guard);
        return -19;
    }
    return guard;
}

bool parseSector(const char* text, uint64_t* out) {
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    *out = v;
    return true;
}

int exitFor(const Status& status) {
    return status.rc > 0 && status.rc < 256 ? status.rc : (status.isOk() ? 0 : 1);
}

int main(int argc, char** argv) try {
    // --journal PATH must come first (H01): the two-slot head journal.
    std::string journal;
    if (argc >= 3 && std::strcmp(argv[1], "--journal") == 0) {
        journal = argv[2];
        argv += 2;
        argc -= 2;
    }
    if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
        std::cout << "bow-recover " TELOSNEX_CHECKPOINT_ID << std::endl;
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[1], "--plan") == 0) {
        const int guard = openGuard(argv[2], O_RDONLY);
        if (guard < 0) return -guard;
        RestorePlan plan;
        base::unique_fd fd(guard);
        const Status status = restoreCore(fd, 0, &plan, "");
        if (!status.isOk()) return exitFor(status);
        std::cout << plan.sector << ' ' << plan.digest << std::endl;
        return 0;
    }
    if (argc == 5 && (std::strcmp(argv[1], "--finish-block0") == 0 ||
                      std::strcmp(argv[1], "--finish-commit") == 0)) {
        uint64_t sector = 0;
        if (journal.empty() || !parseSector(argv[2], &sector)) {
            std::cerr << "usage: bow-recover --journal PATH --finish-block0|--finish-commit SOURCE DIGEST DEV" << std::endl;
            return 64;
        }
        // The rollback finish can use the durable journal to prove a tear.
        Journal checked;
        const Status opened = openJournal(journal, false, checked);
        if (!opened.isOk()) return exitFor(opened);
        base::unique_fd journalFd(checked.fd);
        const bool commit = std::strcmp(argv[1], "--finish-commit") == 0;
        const int guard = openGuard(argv[4], O_RDWR);
        if (guard < 0) return -guard;
        base::unique_fd fd(guard);
        return exitFor(cp_finishBlock0(fd, sector, argv[3],
                                     commit ? FinishMode::Commit : FinishMode::RestoreFinal, journalFd));
    }
    if (argc != 2 || std::strncmp(argv[1], "/dev/", 5) != 0 ||
        std::strstr(argv[1], "/../") != nullptr) {
        std::cerr << "usage: bow-recover [--journal PATH] BLOCK_DEVICE | --plan DEV | --finish-*" << std::endl;
        return 64;
    }
    if (journal.empty()) {
        std::cerr << "usage: bow-recover --journal PATH BLOCK_DEVICE" << std::endl;
        return 64;
    }
    // Hold an exclusive open for the whole restore. Linux refuses it while
    // the device is mounted, is the lower device of a loaded table (such as
    // an active dm-bow mapping), or is claimed by another exclusive opener,
    // and it keeps those away until this process exits.
    const int guard = openGuard(argv[1], O_RDWR);
    if (guard < 0) return -guard;
    base::unique_fd fd(guard);
    return exitFor(restoreCore(fd, 0, nullptr, journal));
} catch (const std::bad_alloc&) {
    fputs("bow-recover: out of memory\n", stderr);
    return ENOMEM;
}
