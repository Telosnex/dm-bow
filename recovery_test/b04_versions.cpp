// SPDX-License-Identifier: Apache-2.0
// B04: recovery across bow-recover versions.
//
// Each slot of a Pi has its own bow-recover in its initramfs. After a failed
// trial, the previous slot restores a log that the trial slot's driver wrote.
// A restore cut by one version can be resumed by another, for example after
// the system partitions are rewritten with a newer release. compat/ holds
// the restore.inc of each release that Telosnex ships (compat/README.md).
// For one of them (COMPAT_SOURCE) and the current src/restore.inc, this suite:
// - restores the same format 3.0 log with both versions and compares,
// - cuts a restore by one version at every write, flush and torn sector set,
//   and resumes it with the other, in both directions,
// - finishes a torn final block-0 write left by one version with the other,
// - checks that both versions refuse, without writing, a log, progress page
//   or journal of a format that they do not know.
#define R03_NO_MAIN
#include "r03_journal.cpp"

#ifndef COMPAT_SOURCE
#define COMPAT_SOURCE "compat/f1a9ce0.inc"
#endif
// The system headers that restore.inc includes are already included, so
// their include guards keep them out of this namespace.
namespace compat {
#include COMPAT_SOURCE
}

namespace b04 {
using namespace r03;

struct Version {
    const char* name;
    Status (*restore)(const Image&);
    Status (*plan)(const Image&, std::string& digest);
    Status (*finish)(const Image&, sector_t sector, const std::string& digest, int journalFd);
};

const Version kCurrent = {
    "current",
    [](const Image& image) { return cp_restoreCheckpointJ(image.path(), 0, image.journalPath()); },
    [](const Image& image, std::string& digest) {
        RestorePlan plan;
        const auto status = cp_planRestore(image.path(), &plan);
        digest = plan.digest;
        return status;
    },
    [](const Image& image, sector_t sector, const std::string& digest, int journalFd) {
        return cp_finishBlock0(image.path(), sector, digest, FinishMode::RestoreFinal, journalFd);
    },
};

const Version kCompat = {
    COMPAT_SOURCE,
    [](const Image& image) {
        return compat::cp_restoreCheckpointJ(image.path(), 0, image.journalPath());
    },
    [](const Image& image, std::string& digest) {
        compat::RestorePlan plan;
        const auto status = compat::cp_planRestore(image.path(), &plan);
        digest = plan.digest;
        return status;
    },
    [](const Image& image, sector_t sector, const std::string& digest, int journalFd) {
        return compat::cp_finishBlock0(image.path(), sector, digest,
                                       compat::FinishMode::RestoreFinal, journalFd);
    },
};

const Version* const kVersions[] = {&kCurrent, &kCompat};

std::string pairName(const Version& writer, const Version& reader) {
    return std::string(writer.name) + " -> " + reader.name;
}

// Runs `run` with the model and the version, and requires no write or flush.
void requireNoWrites(Image& image, const char* what, const std::function<void()>& run) {
    Model model(image);
    UseModel use(model);
    run();
    require(model.events.empty(), what);
}

// Both versions plan and restore the same log to the same bytes.
size_t sameResult() {
    std::optional<Disk> result;
    std::string digest;
    for (const auto* version : kVersions) {
        Image image;
        setup(image);
        std::string planned;
        requireNoWrites(image, "plan wrote", [&] {
            require(version->plan(image, planned).isOk(), "plan");
        });
        require(version->restore(image).isOk(), "restore");
        const Snapshot after(image);
        require(after.disk[0] == filled('A') && after.disk[3] == filled('B') &&
                    after.disk[6] == filled('C'), "restore reached generation A");
        if (result) {
            require(after.disk == *result, "versions restore to different bytes");
            require(planned == digest, "versions plan different final writes");
        }
        result = after.disk;
        digest = planned;
    }
    return 1;
}

// One version restores with a cut at every write and flush; the other one
// resumes from each durable state.
size_t crossCuts(const Version& writer, const Version& reader) {
    Image image;
    setup(image);
    restoreWith = writer.restore;
    Model clean(image);
    require(restore(clean).isOk(), "clean restore by the writer");
    const Disk expected = clean.stable.disk;
    restoreWith = reader.restore;
    std::optional<Snapshot> tornFinal;
    std::optional<Snapshot> tornCursor;
    size_t cuts = checkEvents(image, clean.events, expected, &tornFinal, &tornCursor);

    // The writer left a torn progress page; the reader repairs it from the
    // writer's journal. Then cut the reader's repair too.
    require(tornCursor.has_value(), "must exercise a torn progress page");
    tornCursor->install(image);
    Model repair(image);
    require(restore(repair).isOk() && repair.stable.disk == expected, "repair torn progress page");
    cuts += checkEvents(image, repair.events, expected);

    // The writer tore its final block-0 write; the reader's --finish-block0
    // completes it from the writer's journal.
    require(tornFinal.has_value(), "must exercise a torn final write");
    tornFinal->install(image);
    const base::unique_fd journalFd(open(image.journalPath().c_str(), O_RDONLY));
    require(journalFd >= 0, "open journal");
    require(reader.finish(image, 2 * kSectorsPerBlock, digestOf(expected[0]), journalFd).isOk(),
            "finish a torn final write");
    require(Snapshot(image).disk == expected, "finish restored generation A");
    restoreWith = kCurrent.restore;
    return cuts + 1;
}

void requireRefused(Image& image, const Version& version, const char* what) {
    std::string digest;
    requireNoWrites(image, what, [&] {
        require(!version.plan(image, digest).isOk(), what);
        require(!version.restore(image).isOk(), what);
    });
}

// A log head of another format version, sealed correctly by its writer.
// 2.0 and 1.0 are older formats; 3.1 and 4.0 stand for future ones.
size_t unknownLogVersions(const Version& version) {
    size_t n = 0;
    for (uint16_t format : {uint16_t{0x0100}, uint16_t{0x0200}, uint16_t{0x0301}, uint16_t{0x0400}}) {
        Image image;
        const auto head = seedOne(image);
        image.put(0, resealed<Head>(head, 0, [&](auto& ls) { ls.header_version = format; }));
        requireRefused(image, version, "refuse an unknown log version");
        ++n;
    }
    return n;
}

// Rewrite both journal slots as another writer would: the trailer magic
// ("SCR2" for a future journal format), and optionally the progress tag of
// the saved pages. The CRCs stay valid for the new bytes.
void retagJournal(Image& image, uint32_t magic, std::optional<uint32_t> pageTag = std::nullopt) {
    const auto bytes = image.journalBytes();
    for (unsigned slot = 0; slot < 2; ++slot) {
        Block page;
        memcpy(page.data(), bytes.data() + slot * kJournalSlotBytes, kBlock);
        uint32_t t[4];
        memcpy(t, bytes.data() + slot * kJournalSlotBytes + kJournalTrailerOffset, sizeof(t));
        if (t[0] != kJournalMagic) continue;
        if (pageTag) page = sealed(page, *pageTag);
        uint32_t crc = UINT32_MAX;
        crc32(page.data(), kBlock, &crc);
        const uint32_t tail[3] = {magic, t[1], t[2]};
        crc32(tail, sizeof(tail), &crc);
        const uint32_t trailer[4] = {magic, t[1], t[2], crc};
        image.putJournal(slot, 0, page.data(), kBlock);
        image.putJournal(slot, kJournalTrailerOffset, trailer, sizeof(trailer));
    }
}

// A progress page sealed with another tag ("WOB2"), as a future version that
// changed the page would write it, with its journal in the current format
// and in a future one. The journal's copy of the page has the same tag.
size_t unknownProgressTag(const Version& version) {
    constexpr uint32_t kFutureTag = 0x32424f57;
    size_t n = 0;
    for (const uint32_t magic : {kJournalMagic, uint32_t{0x32524353}}) {
        Image image;
        seedChain(image);
        RestorePlan plan;
        require(cp_planRestore(image.path(), &plan).isOk(), "plan");
        require(image.restoreJ(1).rc == EAGAIN, "partial restore");
        image.put(0, sealed(image.get(0), kFutureTag));
        retagJournal(image, magic, kFutureTag);
        requireRefused(image, version, "refuse an unknown progress tag");
        // The boot's resume path runs --finish-block0 after the restore.
        requireNoWrites(image, "finish wrote over an unknown progress page", [&] {
            const base::unique_fd journalFd(open(image.journalPath().c_str(), O_RDONLY));
            require(journalFd >= 0, "open journal");
            require(version.finish(image, plan.sector, plan.digest, journalFd).rc == 24,
                    "finish refuses an unknown progress page");
        });
        ++n;
    }
    return n;
}

// A torn block 0 with a journal that the version cannot read must stop
// without a write. The journal is the only proof of which bytes are valid.
size_t unknownJournal(const Version& version) {
    Image image;
    setup(image);
    restoreWith = kCurrent.restore;
    Model clean(image);
    require(restore(clean).isOk(), "clean restore");
    const Disk expected = clean.stable.disk;
    std::optional<Snapshot> tornFinal;
    std::optional<Snapshot> tornCursor;
    checkEvents(image, clean.events, expected, &tornFinal, &tornCursor);
    size_t n = 0;
    for (const auto* torn : {&tornCursor, &tornFinal}) {
        require(torn->has_value(), "torn fixture");
        (*torn)->install(image);
        retagJournal(image, 0x32524353);  // pages unchanged
        const Snapshot before(image);
        requireNoWrites(image, "unknown journal wrote", [&] {
            require(!version.restore(image).isOk(), "refuse a torn head with an unknown journal");
            const base::unique_fd journalFd(open(image.journalPath().c_str(), O_RDONLY));
            require(journalFd >= 0, "open journal");
            require(version.finish(image, 2 * kSectorsPerBlock, digestOf(expected[0]), journalFd).rc == 24,
                    "finish refuses with an unknown journal");
        });
        require(Snapshot(image).disk == before.disk, "unknown journal changed the disk");
        ++n;
    }
    return n;
}

int run() {
    unsigned failed = 0;
    auto check = [&](const std::string& name, const std::function<size_t()>& test) {
        try {
            const auto n = test();
            std::cout << "PASS " << name << " (" << n << ")\n";
        } catch (const std::exception& err) {
            std::cout << "FAIL " << name << ": " << err.what() << '\n';
            ++failed;
        }
        restoreWith = kCurrent.restore;
    };
    std::cout << "compat " << COMPAT_SOURCE << '\n';
    check("same_result", sameResult);
    for (const auto* writer : kVersions) {
        for (const auto* reader : kVersions) {
            if (writer == reader) continue;
            check("cross_cuts " + pairName(*writer, *reader), [=] { return crossCuts(*writer, *reader); });
        }
    }
    for (const auto* version : kVersions) {
        const std::string name = version->name;
        check("unknown_log_versions " + name, [=] { return unknownLogVersions(*version); });
        check("unknown_progress_tag " + name, [=] { return unknownProgressTag(*version); });
        check("unknown_journal " + name, [=] { return unknownJournal(*version); });
    }
    return failed == 0 ? 0 : 1;
}
}  // namespace b04

int main() {
    return b04::run();
}
