// SPDX-License-Identifier: Apache-2.0
// Run real recovery against a simulated volatile write cache on both files.
// Inject a crash at every write/flush and retry from the resulting bytes.
#define main r03_b01_main
#include "recovery_test.cpp"
#undef main

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __real_pwrite(int, const void*, size_t, off_t);
extern "C" ssize_t __real_pread(int, void*, size_t, off_t);
extern "C" int __real_fsync(int);

namespace r03 {
using namespace recovery_test;
using Disk = std::array<Block, kImageBlocks>;

struct Snapshot {
    Disk disk;
    std::vector<char> journal;
    explicit Snapshot(const Image& image) : journal(image.journalBytes()) {
        require(__real_pread(image.fd(), &disk, sizeof(disk), 0) == sizeof(disk), "snapshot");
    }
    void install(Image& image) const {
        require(__real_pwrite(image.fd(), &disk, sizeof(disk), 0) == sizeof(disk), "install disk");
        for (unsigned slot = 0; slot < 2; ++slot) {
            image.putJournal(slot, 0, journal.data() + slot * kJournalSlotBytes, kJournalSlotBytes);
        }
    }
    char* at(bool onJournal, off_t offset) {
        return (onJournal ? journal.data() : reinterpret_cast<char*>(&disk)) + offset;
    }
};

struct Event {
    Snapshot stable;
    Snapshot before;
    Snapshot after;
    bool journal;
    off_t offset;
    size_t bytes;  // zero for a successful flush
};

struct Model {
    Image& image;
    Snapshot stable;
    std::vector<Event> events;
    bool capture;
    bool shortJournalRead = false;
    explicit Model(Image& image, bool capture = true)
        : image(image), stable(image), capture(capture) {}
    void finishWrite(Snapshot before, bool journal, off_t offset, size_t bytes) {
        if (capture) events.push_back({stable, std::move(before), Snapshot(image), journal, offset, bytes});
    }
    void flush(int fd) {
        struct stat diskStat, stat;
        require(fstat(fd, &stat) == 0 && fstat(image.fd(), &diskStat) == 0, "stat flush fd");
        const bool toJournal = stat.st_ino != diskStat.st_ino || stat.st_dev != diskStat.st_dev;
        Snapshot now(image);
        if (capture) events.push_back({stable, now, now, toJournal, 0, 0});
        if (toJournal) stable.journal = now.journal;
        else stable.disk = now.disk;
    }
};
Model* active;
struct UseModel {
    explicit UseModel(Model& model) { active = &model; }
    ~UseModel() { active = nullptr; }
};
}  // namespace r03

extern "C" ssize_t __wrap_write(int fd, const void* buf, size_t n) {
    using namespace r03;
    if (!active || !active->capture) return __real_write(fd, buf, n);
    Snapshot before(active->image);
    const auto offset = lseek64(fd, 0, SEEK_CUR);
    const auto result = __real_write(fd, buf, n);
    require(result == static_cast<ssize_t>(n), "write");
    active->finishWrite(std::move(before), false, offset, n);
    return result;
}
extern "C" ssize_t __wrap_pwrite(int fd, const void* buf, size_t n, off_t offset) {
    using namespace r03;
    if (!active || !active->capture) return __real_pwrite(fd, buf, n, offset);
    Snapshot before(active->image);
    const auto result = __real_pwrite(fd, buf, n, offset);
    require(result == static_cast<ssize_t>(n), "pwrite journal");
    active->finishWrite(std::move(before), true, offset, n);
    return result;
}
extern "C" ssize_t __wrap_pread(int fd, void* buf, size_t n, off_t offset) {
    using namespace r03;
    if (active && active->shortJournalRead && fd != active->image.fd() && offset == kJournalSlotBytes) {
        // Fixture snapshots read the journal from offset zero; this is a
        // journal slot read (the newest slot in the selected fault case).
        require(n == kBlock, "slot read size");
        return __real_pread(fd, buf, n - 1, offset);
    }
    return __real_pread(fd, buf, n, offset);
}
extern "C" int __wrap_fsync(int fd) {
    if (!r03::active) return __real_fsync(fd);
    r03::active->flush(fd);
    return 0;
}

namespace r03 {
// The restore that runs under the model. B04 points it at another recovery
// version, so a cut left by one version is resumed by the other.
Status (*restoreWith)(const Image&) = [](const Image& image) { return image.restoreJ(); };

Status restore(Model& model) {
    UseModel use(model);
    return restoreWith(model.image);
}

// Two pages; two newer records read and then overwrite the same backup,
// requiring a cursor barrier. Another newer record overwrites a block that
// holds the older page until it is restored. This forces preflight to follow
// a relocated predecessor, and replay to consume both types of cursor.
void setup(Image& image) {
    seedOne(image);
    const auto older = image.get(0);
    image.put(7, filled('X'));
    image.put(8, older);
    image.put(11, filled('L'));
    image.put(12, filled('M'));
    image.put(0, logBlock(1, {entry(0, 7, older), entry(7, 8, older),
                             entry(11, 12, filled('M')), entry(10, 11, filled('L'))}));
}

size_t checkCut(Image& image, const Snapshot& state, const Disk& expected) {
    state.install(image);
    Model retry(image, false);
    const auto status = restore(retry);
    if ((status.rc != 0 && status.rc != EINVAL) || retry.stable.disk != expected ||
        Snapshot(image).disk != expected) {
        throw std::runtime_error("cut does not resume to durable A (status " + std::to_string(status.rc) + ")");
    }
    return 1;
}

size_t checkEvents(Image& image, const std::vector<Event>& events, const Disk& expected,
                   std::optional<Snapshot>* redoCut = nullptr,
                   std::optional<Snapshot>* cursorCut = nullptr) {
    size_t n = 0;
    for (size_t i = 0; i < events.size(); ++i) {
        const auto& e = events[i];
        try {
            n += checkCut(image, e.stable, expected);  // lose all writes after prior flush
            n += checkCut(image, e.before, expected);  // cut before the operation
            n += checkCut(image, e.after, expected);   // cut with every operation landed
            if (e.bytes == 0) continue;
            // Independently persist any subset of sectors from this write, plus
            // either none or all of the preceding unflushed writes.
            const unsigned pieces = (e.bytes + kSectorSize - 1) / kSectorSize;
            require(pieces <= 8, "fixture write fits in one block");
            for (unsigned mask = 1; mask < (1u << pieces) - 1; ++mask) {
                for (bool keepBefore : {false, true}) {
                    auto state = keepBefore ? e.before : e.stable;
                    auto after = e.after;
                    for (unsigned sector = 0; sector < pieces; ++sector) {
                        const size_t offset = sector * kSectorSize;
                        if (mask & (1u << sector)) {
                            memcpy(state.at(e.journal, e.offset + offset),
                                   after.at(e.journal, e.offset + offset),
                                   std::min<size_t>(e.bytes - offset, kSectorSize));
                        }
                    }
                    if (redoCut && !e.journal && e.offset == 0 && after.disk[0] == expected[0] &&
                        mask == 4 && keepBefore) *redoCut = state;
                    if (cursorCut && !e.journal && e.offset == 0 && mask == 128 && keepBefore &&
                        readLogWord(e.before.disk[0].data()) == kPartialRestoreMagic &&
                        readLogWord(e.after.disk[0].data()) == kPartialRestoreMagic &&
                        state.disk[0] != e.before.disk[0] && state.disk[0] != e.after.disk[0]) {
                        *cursorCut = state;
                    }
                    n += checkCut(image, state, expected);
                }
            }
            if (e.journal && e.bytes < kSectorSize) {
                // An interrupted or short trailer write, including a trailer
                // that overwrites a stale older step in this slot.
                auto after = e.after;
                for (size_t bytes = 1; bytes < e.bytes; ++bytes) {
                    auto state = e.before;
                    memcpy(state.at(true, e.offset), after.at(true, e.offset), bytes);
                    n += checkCut(image, state, expected);
                }
            }
        } catch (const std::exception& err) {
            throw std::runtime_error("event " + std::to_string(i) + " (" +
                                     (e.journal ? "journal" : "device") + ", offset " +
                                     std::to_string(e.offset) + "): " + err.what());
        }
    }
    return n;
}

void planIsReadOnly(Image& image, bool valid) {
    // This check is also used for refusals: no write attempts, even if they
    // would put the same bytes back.
    RestorePlan plan;
    Model model(image);
    UseModel use(model);
    require(cp_planRestore(image.path(), &plan).isOk() == valid, "plan result");
    require(model.events.empty(), "plan must not issue writes or flushes");
}

size_t run() {
    Image image;
    setup(image);
    const Snapshot start(image);
    planIsReadOnly(image, true);
    Model clean(image);
    require(restore(clean).isOk(), "clean restore");
    const Disk expected = clean.stable.disk;
    require(expected[0] == filled('A') && expected[3] == filled('B') && expected[6] == filled('C') &&
            expected[10] == filled('L') && expected[11] == filled('M'), "expected generation A");
    std::optional<Snapshot> tornFinal;
    std::optional<Snapshot> tornCursor;
    size_t cuts = checkEvents(image, clean.events, expected, &tornFinal, &tornCursor);
    require(tornCursor.has_value(), "must exercise intermediate cursor repair");
    tornCursor->install(image);
    Model repair(image);
    require(restore(repair).isOk() && repair.stable.disk == expected, "repair intermediate cursor");
    cuts += checkEvents(image, repair.events, expected);

    tornCursor->install(image);
    auto unrelatedCursor = tornCursor->disk[0];
    unrelatedCursor[6 * kSectorSize] ^= 1;
    image.put(0, unrelatedCursor);
    Model badCursor(image);
    require(restore(badCursor).rc == EINVAL && badCursor.events.empty(),
            "a WOB signature alone is not authority to replay a journal");
    require(tornFinal.has_value(), "must exercise terminal redo");

    // Cut the redo itself, with the original tear still present in some
    // sectors. It must remain redoable from the same journal slot.
    tornFinal->install(image);
    Model redo(image);
    restore(redo);
    require(redo.stable.disk == expected && !redo.events.empty(), "terminal redo did not run");
    cuts += checkEvents(image, redo.events, expected);

    tornFinal->install(image);
    const base::unique_fd journalFd(open(image.journalPath().c_str(), O_RDONLY));
    require(journalFd >= 0, "open finish journal");
    require(cp_finishBlock0(image.path(), 2 * kSectorsPerBlock, digestOf(expected[0]),
                            FinishMode::RestoreFinal, journalFd).isOk(), "finish can use terminal proof");
    require(Snapshot(image).disk == expected, "finish restores durable A image");

    // A stale final journal from a previous restore is not authority to
    // repair unrelated data even when the saved copy happens to be present.
    tornFinal->install(image);
    auto corrupt = filled('X');
    // A matching first sector fooled the old --finish-block0 test.
    memcpy(corrupt.data(), expected[0].data(), kSectorSize);
    image.put(0, corrupt);
    require(cp_finishBlock0(image.path(), 2 * kSectorsPerBlock, digestOf(expected[0]),
                            FinishMode::RestoreFinal, journalFd).rc == 24, "finish rejects stale journal");
    require(image.get(0) == corrupt, "finish refusal wrote");
    const Snapshot unrelated(image);
    planIsReadOnly(image, false);
    Model stale(image);
    require(restore(stale).rc == EINVAL && stale.events.empty(), "stale journal must not write");
    require(Snapshot(image).disk == unrelated.disk, "stale journal changed disk");

    // Cut after the first cursor; inject an unreadable latest slot. Even a
    // valid on-device cursor must not treat this I/O error as a torn slot.
    start.install(image);
    require(image.restoreJ(1).rc == EAGAIN, "partial fixture");
    Model unreadable(image);
    unreadable.shortJournalRead = true;
    require(restore(unreadable).rc == EIO && unreadable.events.empty(), "short journal read must not write");
    return cuts;
}
}  // namespace r03

#ifndef R03_NO_MAIN
int main() {
    try {
        const auto cuts = r03::run();
        std::cout << "PASS r03_journal (" << cuts << " cuts; no writes on plan or refusal)\n";
        return 0;
    } catch (const std::exception& err) {
        std::cerr << "FAIL r03_journal: " << err.what() << '\n';
        return 1;
    }
}
#endif
