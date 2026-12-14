// SPDX-License-Identifier: Apache-2.0
// Host-only fixture. Every recovery call uses an anonymous temporary image
// created by the tests, never a user-supplied device path.
#include <bits/stdc++.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

struct Status {
    int rc = 0;
    bool isOk() const { return rc == 0; }
    static Status ok() { return {}; }
};
Status error(int code, const std::string&) { return {code}; }
Status error(const std::string& message) { return error(EIO, message); }
namespace base {
struct unique_fd {
    int fd;
    explicit unique_fd(int n) : fd(n) {}
    ~unique_fd() { if (fd >= 0) close(fd); }
    operator int() const { return fd; }
};
}

struct Interruption {};
[[noreturn]] void ioFailure() { throw std::system_error(errno, std::generic_category()); }

#ifndef RESTORE_SOURCE
#define RESTORE_SOURCE "../src/restore.inc"
#endif
#include RESTORE_SOURCE

#ifdef B01_INJECT_SHORT_READ
// Intercept recovery's initial and relocated reads, not fixture pread calls.
int readsBeforeShort = -1;
extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __wrap_read(int fd, void* buffer, size_t count) {
    if (readsBeforeShort == 0 && count != 0) {
        readsBeforeShort = -1;
        return __real_read(fd, buffer, count - 1);
    }
    if (readsBeforeShort > 0) --readsBeforeShort;
    return __real_read(fd, buffer, count);
}
#endif

namespace recovery_test {
constexpr unsigned kBlock = 4096;
constexpr unsigned kSectorsPerBlock = kBlock / kSectorSize;
constexpr unsigned kImageBlocks = 16;
using Block = std::array<char, kBlock>;

// Format 3.0 as the driver writes it (D13; 2.0 plus head_seq and mirror). Defined
// here, not taken from the recovery source, so the same fixture also builds
// against older sources. Fixture heads have no mirror (sector 0 = none).
constexpr uint16_t kVersion2 = 0x0300;
constexpr uint32_t kBowTag = 0x32574f42;  // "BOW2"
constexpr uint32_t kUncheckedFlag = 1;
struct Head {
    uint32_t magic;
    uint16_t header_version;
    uint16_t header_size;
    uint32_t block_size;
    uint32_t count;
    uint32_t sequence;
    uint64_t sector0;
    uint64_t head_seq;
    uint64_t mirror;
} __attribute__((packed));
static_assert(sizeof(Head) == 44);

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class Image {
    char path_[32] = "/tmp/recovery-test-XXXXXX";
    base::unique_fd fd_;
    char jpath_[32] = "/tmp/recovery-journal-XXXXXX";
    base::unique_fd journal_;

  public:

    Image() : fd_(mkstemp(path_)), journal_(mkstemp(jpath_)) {
        require(fd_ >= 0, "mkstemp");
        require(journal_ >= 0, "mkstemp journal");
        // Keep the image accessible by fd but leave no path to clean up on failure.
        require(unlink(path_) == 0, "unlink");
        require(unlink(jpath_) == 0, "unlink journal");
        require(ftruncate(fd_, kImageBlocks * kBlock) == 0, "ftruncate");
        // H01: the journal is zeroed, 16384 bytes (two slots, see openJournal).
        require(ftruncate(journal_, kJournalSize) == 0, "ftruncate journal");
    }
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    std::string path() const { return "/proc/self/fd/" + std::to_string(int(fd_)); }
    int fd() const { return fd_; }
    Status restore(int limit = 0) const { return cp_restoreCheckpoint(path(), limit); }
    // H01: restore with the journal (fd-backed, zeroed at construction).
    Status restoreJ(int limit = 0) const { return cp_restoreCheckpointJ(path(), limit, journalPath()); }
    std::string journalPath() const { return "/proc/self/fd/" + std::to_string(int(journal_)); }
    // Journal slot bytes (slot 0 or 1, offset within the slot).
    void putJournal(unsigned slot, size_t offset, const void* data, size_t size) {
        require(pwrite(journal_, data, size, slot * kJournalSlotBytes + offset) == ssize_t(size),
                "fixture journal pwrite");
    }
    std::vector<char> journalBytes() const {
        std::vector<char> all(kJournalSize);
        require(pread(journal_, all.data(), all.size(), 0) == ssize_t(all.size()), "journal pread");
        return all;
    }

    void put(unsigned block, const Block& data) {
        require(pwrite(fd_, data.data(), data.size(), block * kBlock) == kBlock, "fixture pwrite");
    }
    Block get(unsigned block) const {
        Block data{};
        require(pread(fd_, data.data(), data.size(), block * kBlock) == kBlock, "fixture pread");
        return data;
    }
};

Block filled(char value) {
    Block data;
    data.fill(value);
    return data;
}

log_entry entry(unsigned source, unsigned dest, const Block& data) {
    uint32_t crc = source;
    crc32(data.data(), data.size(), &crc);
    return {sector_t(source) * kSectorsPerBlock, sector_t(dest) * kSectorsPerBlock, kBlock, crc};
}

// Seal a page the way dm-bow does: tag, then crc32 (seed ~0, no final xor)
// of everything before the CRC word.
Block sealed(Block data, uint32_t tag = kBowTag) {
    memcpy(data.data() + kBlock - 8, &tag, sizeof(tag));
    uint32_t crc = UINT32_MAX;
    crc32(data.data(), kBlock - 4, &crc);
    memcpy(data.data() + kBlock - 4, &crc, sizeof(crc));
    return data;
}

Block logBlock(uint32_t sequence, std::initializer_list<log_entry> entries,
               uint32_t magic = kMagic, sector_t live = kSectorsPerBlock) {
    Block data{};
    const Head header{magic, kVersion2, sizeof(Head), kBlock,
                      static_cast<uint32_t>(entries.size()), sequence, live, 0, 0};
    require(sizeof(header) + entries.size() * sizeof(log_entry) <= data.size(), "fixture log size");
    memcpy(data.data(), &header, sizeof(header));
    std::copy_n(reinterpret_cast<const char*>(entries.begin()), entries.size() * sizeof(log_entry),
                data.data() + sizeof(header));
    return sealed(data);
}

void fresh() {
    Image image;
    const auto original = filled('A');
    image.put(2, original);
    image.put(0, logBlock(0, {entry(0, 2, original)}));
    require(image.restore().isOk(), "restore valid fresh log");
    require(image.get(0) == original, "restored original head");
}
// Record both status and the complete image. Checking just sector zero could
// miss a data write accidentally performed before a later validation error.
void rejected(const Image& image) {
    std::array<Block, kImageBlocks> before{};
    for (unsigned i = 0; i < before.size(); ++i) before[i] = image.get(i);
    const auto status = image.restore();
    for (unsigned i = 0; i < before.size(); ++i)
        require(image.get(i) == before[i], "recovery wrote before rejecting damaged log");
    require(!status.isOk(), "recovery accepted damaged log");
}

template <typename T, typename F>
Block change(Block data, size_t offset, F mutate) {
    T record;
    memcpy(&record, data.data() + offset, sizeof(record));
    mutate(record);
    memcpy(data.data() + offset, &record, sizeof(record));
    return data;
}

// Change a sealed head and seal it again, so the test reaches the check
// named by the mutation instead of the page CRC.
template <typename T, typename F>
Block resealed(const Block& data, size_t offset, F mutate) {
    return sealed(change<T>(data, offset, mutate));
}

Block seedOne(Image& image) {
    const auto original = filled('A');
    image.put(2, original);
    image.put(4, filled('B'));
    image.put(5, filled('C'));
    const auto head = logBlock(0, {entry(0, 2, original), entry(3, 4, image.get(4)),
                                   entry(6, 5, image.get(5))});
    image.put(0, head);
    return head;
}

// The newest entry restores the previous log page's backing block, which was
// overwritten during the trial. Both preflight and replay must follow it.
void seedChain(Image& image) {
    const auto head = seedOne(image);
    image.put(7, filled('X'));
    image.put(8, head);
    image.put(0, logBlock(1, {entry(0, 7, head), entry(7, 8, head)}));
}

void chain() {
    Image image;
    seedChain(image);
    require(image.restore().isOk(), "restore relocated predecessor");
    require(image.get(0) == filled('A') && image.get(3) == filled('B') &&
                image.get(6) == filled('C'), "restored complete chain");
}

void resume() {
    for (int cut = 1; cut <= 4; ++cut) {
        Image image;
        seedChain(image);
        require(image.restore(cut).rc == EAGAIN, "interrupt after record");
        require(image.restore().isOk(), "resume valid log");
        require(image.get(0) == filled('A') && image.get(3) == filled('B') &&
                    image.get(6) == filled('C'), "restored complete chain after resume");
    }
}

void bad_header(const std::function<void(Head&)>& mutate) {
    Image image;
    const auto head = seedOne(image);
    image.put(0, resealed<Head>(head, 0, mutate));
    rejected(image);
}

void bad_entry(unsigned index, const std::function<void(log_entry&)>& mutate) {
    Image image;
    const auto head = seedOne(image);
    const size_t offset = sizeof(Head) + index * sizeof(log_entry);
    image.put(0, resealed<log_entry>(head, offset, mutate));
    rejected(image);
}

void bad_partial(const std::function<void(Image&)>& mutate) {
    Image image;
    seedChain(image);
    require(image.restore(1).rc == EAGAIN, "seed partial head");
    mutate(image);
    rejected(image);
}

void missing_link() {
    Image image;
    seedChain(image);
    const auto replacement = filled('N');
    image.put(8, replacement);
    image.put(0, logBlock(1, {entry(0, 7, replacement), entry(7, 8, replacement)}));
    rejected(image);
}

void bad_chain_sequence() {
    Image image;
    const auto predecessor = resealed<Head>(seedOne(image), 0,
                                            [](auto& ls) { ls.sequence = 1; });
    image.put(7, predecessor);
    image.put(0, logBlock(1, {entry(0, 7, predecessor)}));
    rejected(image);
}

void missing_sequence() {
    Image image;
    const auto predecessor = seedOne(image);
    image.put(7, predecessor);
    image.put(0, logBlock(0, {entry(0, 7, predecessor)}));
    rejected(image);
}

void eof() {
    Image image;
    seedOne(image);
    require(ftruncate(image.fd(), kBlock - 1) == 0, "fixture truncate");
    const auto status = image.restore();
    require(!status.isOk() && lseek64(image.fd(), 0, SEEK_END) == kBlock - 1,
            "reject truncated head without extending image");
}

void zero_crc_link() {
    Image image;
    const Block blank{};
    image.put(2, blank);
    const auto link = entry(0, 2, blank);
    require(link.checksum == 0, "zero is also a valid CRC");
    image.put(0, logBlock(0, {link}));
    require(image.restore().isOk() && image.get(0) == blank, "replay genuine zero CRC link");
}

// B09: a live first-block relocation is marked by a flag. Its data may have
// changed after the copy, so the CRC is not checked.
void unchecked_relocation() {
    Image image;
    const auto head = seedOne(image);
    image.put(4, filled('L'));  // live block 0 written after the copy
    const size_t offset = sizeof(Head) + sizeof(log_entry);
    image.put(0, resealed<log_entry>(head, offset, [](auto& le) {
        le.size |= kUncheckedFlag;
        le.checksum = 0;
    }));
    require(image.restore().isOk() && image.get(0) == filled('A') &&
                image.get(3) == filled('L') && image.get(6) == filled('C'),
            "replay a flagged relocation without a CRC");
}

// A plain zero CRC is an ordinary value. It no longer means "no CRC".
void zero_crc_not_optional() {
    bad_entry(1, [](auto& le) { le.checksum = 0; });
}

// The B01 gap: a damaged count that still looks plausible. Without a head
// CRC this was a shorter valid log.
void head_count_damage() {
    Image image;
    const auto head = seedOne(image);
    image.put(0, change<Head>(head, 0, [](auto& ls) { --ls.count; }));
    rejected(image);
}

void head_byte_damage() {
    for (size_t offset : {size_t{4}, size_t{40}, size_t{100}, size_t{kBlock - 9},
                          size_t{kBlock - 8}, size_t{kBlock - 1}}) {
        Image image;
        auto head = seedOne(image);
        head[offset] ^= 0x10;
        image.put(0, head);
        rejected(image);
    }
}

// Exactly what a format 1.0 driver wrote: version 0x100, zero trailer.
void legacy_v1_head() {
    Image image;
    auto head = change<Head>(seedOne(image), 0, [](auto& ls) { ls.header_version = 0x100; });
    std::fill(head.end() - 8, head.end(), 0);
    image.put(0, head);
    rejected(image);
    const auto status = image.restore();
    require(status.rc == EINVAL, "refuse 1.0 log");
}

void legacy_v1_sealed() {
    bad_header([](auto& ls) { ls.header_version = 0x100; });
}

// A fresh head must carry the driver's tag, not the recovery progress tag.
void head_wrong_tag() {
    Image image;
    seedOne(image);
    image.put(0, sealed(image.get(0), 0x31424f57));
    rejected(image);
}

// Older pages are sealed by the driver too. A link CRC that matches a
// broken older page must not make it acceptable.
void predecessor_unsealed() {
    Image image;
    auto predecessor = seedOne(image);
    predecessor[kBlock - 1] ^= 1;
    image.put(7, filled('X'));
    image.put(8, predecessor);
    image.put(0, logBlock(1, {entry(0, 7, predecessor), entry(7, 8, predecessor)}));
    rejected(image);
}

// H01: digest, plan and finish. The plan must name the block the restore
// writes last, and finish must complete a torn final write and nothing else.
void h01_sha256_vectors() {
    require(sha256Hex("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "sha256 empty");
    require(sha256Hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "sha256 abc");
    const std::string m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    require(sha256Hex(m.data(), m.size()) ==
                "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
            "sha256 56 bytes");
    const std::string block(kBlock, 'A');
    require(sha256Hex(block.data(), block.size()) ==
                sha256Hex(reinterpret_cast<const char*>(filled('A').data()), kBlock),
            "sha256 block");
}

std::string digestOf(const Block& b) { return sha256Hex(b.data(), b.size()); }

// The state after a restore has replayed everything except the final
// block-0 write: block 0 holds a partial cursor (index 0 still to replay).
void h01_cursor_state(Image& image) {
    seedOne(image);
    require(image.restore(2).rc == EAGAIN, "partial restore stops before the final write");
    const Block cursor = image.get(0);
    uint32_t magic;
    memcpy(&magic, cursor.data(), sizeof(magic));
    require(magic == kPartialRestoreMagic, "cursor left in block 0");
}

// BOOT's armed abort runs `--plan` on a device cut right after CHECKPOINT:
// the head is written, no data changed, and the log may hold a relocation
// entry. The plan must exit ok, name the final write, and write nothing.
void h01_plan_after_checkpoint() {
    Image image;
    seedChain(image);
    std::array<Block, kImageBlocks> before{};
    for (unsigned i = 0; i < before.size(); ++i) before[i] = image.get(i);
    RestorePlan plan;
    require(cp_planRestore(image.path(), &plan).isOk(), "plan after checkpoint");
    require(plan.sector != 0 && plan.digest.size() == 64, "plan names a final write");
    for (unsigned i = 0; i < before.size(); ++i)
        require(image.get(i) == before[i], "plan after checkpoint wrote");
}

// H01 journal tests. Every restore step with a cursor change, including link
// steps, is cut by tearing block 0 to a prefix of the next head (1..7 sectors)
// with the journal holding that next page. The journal redo must restore the
// clean state. No skipped steps.
void h01_journal_every_step() {
    Image clean;
    seedChain(clean);
    require(clean.restoreJ().isOk(), "clean journal restore");
    std::array<Block, kImageBlocks> want{};
    for (unsigned i = 0; i < want.size(); ++i) want[i] = clean.get(i);

    unsigned steps = 0;
    for (int k = 1; k < 64; ++k) {
        Image before;
        seedChain(before);
        const auto st = before.restoreJ(k);
        if (st.rc != EAGAIN) break;  // completed before step k
        Image after;
        seedChain(after);
        {
            const auto r = after.restoreJ(k + 1);
            require(r.rc == EAGAIN || r.isOk(), "step k+1");
        }
        const Block oldHead = before.get(0);
        const Block newHead = after.get(0);
        if (oldHead == newHead) continue;  // no block-0 write at this step
        ++steps;
        for (unsigned sectors = 1; sectors < kSectorsPerBlock; ++sectors) {
            Image image;
            seedChain(image);
            const auto r = image.restoreJ(k + 1);
            require(r.rc == EAGAIN || r.isOk(), "cut run");
            // The block-0 write of step k+1 was torn: prefix of the new head, the rest old.
            Block torn = oldHead;
            memcpy(torn.data(), newHead.data(), sectors * kSectorSize);
            image.put(0, torn);
            const auto status = image.restoreJ();
            // When the torn write was the final block-0 write, the redo puts the
            // original block 0 back and the log is gone: exit 22 means "already
            // restored" (the finish path then reports it). Anything else must be ok.
            if (!(newHead[0] == 'A' && image.get(0) == newHead && status.rc == 22)) {
                require(status.isOk(), "journal redo resumes");
            }
            for (unsigned i = 0; i < want.size(); ++i)
                require(image.get(i) == want[i], "journal redo restores the clean state");
        }
    }
    require(steps > 0, "some block-0 steps were covered");
}

// A torn journal write (step k+1 slot torn, block 0 still the old valid head):
// the older valid slot and block 0 are enough; the restore is clean.
void h01_journal_torn_write() {
    Image clean;
    seedChain(clean);
    require(clean.restoreJ().isOk(), "clean");
    std::array<Block, kImageBlocks> want{};
    for (unsigned i = 0; i < want.size(); ++i) want[i] = clean.get(i);

    Image after;
    seedChain(after);
    require(after.restoreJ(2).rc == EAGAIN, "reach step 2");
    const Block newHead = after.get(0);
    for (unsigned sectors = 1; sectors <= kSectorsPerBlock; ++sectors) {
        Image image;
        seedChain(image);
        require(image.restoreJ(1).rc == EAGAIN, "reach step 1");
        // Step 2 journal write torn: page prefix lands, trailer does not.
        const unsigned slot = 2 % 2;
        if (sectors < kSectorsPerBlock) {
            image.putJournal(slot, 0, newHead.data(), sectors * kSectorSize);
        } else {
            image.putJournal(slot, 0, newHead.data(), kBlock);  // whole page, no trailer
        }
        const auto status = image.restoreJ();
        require(status.isOk(), "torn journal write resumes");
        for (unsigned i = 0; i < want.size(); ++i)
            require(image.get(i) == want[i], "torn journal write restores the clean state");
    }
}

// A journal that is missing or the wrong size is refused before any write.
void h01_journal_refused() {
    Image image;
    seedChain(image);
    require(image.restoreJ(1).rc == EAGAIN, "seed");
    std::array<Block, kImageBlocks> before{};
    for (unsigned i = 0; i < before.size(); ++i) before[i] = image.get(i);
    char tmpl[] = "/tmp/recovery-journal-small-XXXXXX";
    const int small = mkstemp(tmpl);
    require(small >= 0, "mkstemp small");
    require(unlink(tmpl) == 0, "unlink small");
    require(ftruncate(small, kJournalSize / 2) == 0, "ftruncate small");
    const std::string path = "/proc/self/fd/" + std::to_string(small);
    const auto status = cp_restoreCheckpointJ(image.path(), 0, path);
    close(small);
    require(status.rc == 26, "wrong-size journal exits 26");
    for (unsigned i = 0; i < before.size(); ++i) require(image.get(i) == before[i], "refused wrote");
    const auto missing = cp_restoreCheckpointJ(image.path(), 0, "/proc/self/fd/9999");
    require(missing.rc == 26, "missing journal exits 26");
    for (unsigned i = 0; i < before.size(); ++i) require(image.get(i) == before[i], "refused wrote (missing)");
}

void h01_plan_names_final_write() {
    Image image;
    seedOne(image);
    RestorePlan plan;
    require(cp_planRestore(image.path(), &plan).isOk(), "plan");
    require(plan.sector == 2 * kSectorsPerBlock, "plan names the saved copy of block 0");
    require(plan.digest == digestOf(filled('A')), "plan digest is the original block 0");
    // Plan is read-only.
    require(image.get(0) == logBlock(0, {entry(0, 2, filled('A')), entry(3, 4, filled('B')),
                                          entry(6, 5, filled('C'))}),
            "plan wrote nothing");
    require(image.restore().isOk(), "restore after plan");
    require(digestOf(image.get(0)) == plan.digest, "restore wrote the planned block 0");
}

void h01_finish_requires_terminal_journal() {
    Image image;
    h01_cursor_state(image);
    RestorePlan plan;
    require(cp_planRestore(image.path(), &plan).isOk(), "plan");
    Block torn = image.get(0);
    const Block saved = image.get(2);
    memcpy(torn.data(), saved.data(), kSectorSize);
    image.put(0, torn);
    require(image.restore().rc == EINVAL, "damaged block 0 refused by normal restore");
    require(cp_finishBlock0(image.path(), plan.sector, plan.digest, FinishMode::RestoreFinal).rc == 24,
            "finish refuses a tear without journal evidence");
    require(image.get(0) == torn, "refused finish did not write");
    image.put(0, saved);
    require(cp_finishBlock0(image.path(), plan.sector, plan.digest, FinishMode::RestoreFinal).isOk(),
            "finish of already restored block 0 is a no-op");
}

void h01_finish_refuses_mid_restore() {
    Image image;
    h01_cursor_state(image);
    RestorePlan plan;
    require(cp_planRestore(image.path(), &plan).isOk(), "plan");
    const Block before = image.get(0);
    // Cursor intact: entries still to replay. Finish must not write.
    require(cp_finishBlock0(image.path(), plan.sector, plan.digest, FinishMode::RestoreFinal).rc == 24,
            "finish refuses a valid cursor");
    require(image.get(0) == before, "refused finish wrote nothing");
    // Torn cursor (first sector new, not the saved copy): also refused.
    Block torn = before;
    torn[0] ^= 1;
    image.put(0, torn);
    require(cp_finishBlock0(image.path(), plan.sector, plan.digest, FinishMode::RestoreFinal).rc == 24,
            "finish refuses a torn cursor");
    require(image.get(0) == torn, "refused finish wrote nothing (torn)");
}

void h01_finish_wrong_digest() {
    Image image;
    h01_cursor_state(image);
    const Block before = image.get(0);
    require(cp_finishBlock0(image.path(), 2 * kSectorsPerBlock, std::string(64, '0'),
                            FinishMode::RestoreFinal).rc == 25, "saved copy must match digest");
    require(image.get(0) == before, "wrong digest wrote nothing");
}

void h01_commit_torn_write() {
    // Commit: block 0 holds the head; the live copy holds the final block.
    Image image;
    const auto original = filled('A');
    const auto live = filled('L');
    image.put(2, original);
    image.put(4, live);
    image.put(0, logBlock(0, {entry(0, 2, original)}, kMagic, 4 * kSectorsPerBlock));
    const std::string digest = digestOf(live);
    Block torn = image.get(0);
    memcpy(torn.data(), live.data(), 3 * kSectorSize);  // three sectors of the commit landed
    image.put(0, torn);
    require(cp_finishBlock0(image.path(), 4 * kSectorsPerBlock, digest, FinishMode::Commit).isOk(),
            "commit finish after torn write");
    require(image.get(0) == live, "block 0 is the live copy after commit finish");
    require(cp_finishBlock0(image.path(), 4 * kSectorsPerBlock, digest, FinishMode::Commit).isOk(),
            "commit finish again is a no-op");
}

void h01_commit_untouched_head() {
    Image image;
    const auto original = filled('A');
    const auto live = filled('L');
    image.put(2, original);
    image.put(4, live);
    image.put(0, logBlock(0, {entry(0, 2, original)}, kMagic, 4 * kSectorsPerBlock));
    require(cp_finishBlock0(image.path(), 4 * kSectorsPerBlock, digestOf(live), FinishMode::Commit).isOk(),
            "commit from an untouched head");
    require(image.get(0) == live, "commit wrote the live copy");
}


using Test = std::pair<const char*, std::function<void()>>;
const Test kTests[] = {
    {"fresh", fresh},
    {"chain", chain},
    {"resume", resume},
    {"zero_crc_link", zero_crc_link},
    {"unchecked_relocation", unchecked_relocation},
    {"zero_crc_not_optional", zero_crc_not_optional},
    {"head_count_damage", head_count_damage},
    {"head_byte_damage", head_byte_damage},
    {"legacy_v1_head", legacy_v1_head},
    {"legacy_v1_sealed", legacy_v1_sealed},
    {"head_wrong_tag", head_wrong_tag},
    {"predecessor_unsealed", predecessor_unsealed},
    {"unchecked_link", [] { bad_entry(0, [](auto& le) { le.size |= kUncheckedFlag; le.checksum = 0; }); }},
    {"unchecked_with_crc", [] { bad_entry(1, [](auto& le) { le.size |= kUncheckedFlag; }); }},
    {"unchecked_multi_block", [] { bad_entry(1, [](auto& le) { le.size = 2 * kBlock + kUncheckedFlag; le.checksum = 0; }); }},
    {"unknown_entry_flag", [] { bad_entry(1, [](auto& le) { le.size |= 2; }); }},
    {"version", [] { bad_header([](auto& ls) { ls.header_version = 0x101; }); }},
    {"header_size", [] { bad_header([](auto& ls) { ++ls.header_size; }); }},
    {"block_size", [] { bad_header([](auto& ls) { ls.block_size = 8192; }); }},
    {"count_zero", [] { bad_header([](auto& ls) { ls.count = 0; }); }},
    {"count_large", [] { bad_header([](auto& ls) { ls.count = UINT32_MAX; }); }},
    {"live_alignment", [] { bad_header([](auto& ls) { ++ls.sector0; }); }},
    {"live_bounds", [] { bad_header([](auto& ls) { ls.sector0 = kImageBlocks * kSectorsPerBlock; }); }},
    {"unaligned_source", [] { bad_entry(1, [](auto& le) { ++le.source; }); }},
    {"unaligned_dest", [] { bad_entry(1, [](auto& le) { ++le.dest; le.checksum = 0; }); }},
    {"source_outside", [] { bad_entry(1, [](auto& le) { le.source = kImageBlocks * kSectorsPerBlock; le.checksum = 0; }); }},
    {"source_overflow", [] { bad_entry(1, [](auto& le) { le.source = uint64_t{1} << 55; le.checksum = 0; }); }},
    {"dest_overflow", [] { bad_entry(1, [](auto& le) { le.dest |= uint64_t{1} << 55; }); }},
    {"size_alignment", [] { bad_entry(1, [](auto& le) { ++le.size; }); }},
    {"dest_range_off_end", [] { bad_entry(1, [](auto& le) { le.dest = (kImageBlocks - 1) * kSectorsPerBlock; le.size *= 2; }); }},
    {"overlap", [] { bad_entry(1, [](auto& le) { le.source = le.dest; le.checksum = 0; }); }},
    {"nonlink_head", [] { bad_entry(1, [](auto& le) { le.source = 0; le.checksum = 0; }); }},
    {"bad_link_source", [] { bad_entry(0, [](auto& le) { le.source = kSectorsPerBlock; le.checksum = 0; }); }},
    {"zeroed_link_crc", [] { bad_entry(0, [](auto& le) { le.checksum = 0; }); }},
    {"bad_checksum", [] { bad_entry(0, [](auto& le) { le.checksum ^= 1; }); }},
    {"missing_link", missing_link},
    {"bad_chain_sequence", bad_chain_sequence},
    {"missing_sequence", missing_sequence},
    {"legacy_partial", [] {
         Image image;
         image.put(0, change<Head>(seedOne(image), 0,
                                   [](auto& ls) { ls.magic = kPartialRestoreMagic; }));
         rejected(image);
     }},
    {"partial_bad_count", [] {
         bad_partial([](Image& image) {
             image.put(0, change<Head>(image.get(0), 0, [](auto& ls) { --ls.count; }));
         });
     }},
    {"partial_bad_magic", [] {
         bad_partial([](Image& image) {
             image.put(0, change<Head>(image.get(0), 0, [](auto& ls) { ls.magic = kMagic; }));
         });
     }},
    {"partial_bad_checksum", [] { bad_partial([](Image& image) { image.put(2, filled('D')); }); }},
    {"partial_missing_link", [] { bad_partial([](Image& image) { image.put(8, filled('D')); }); }},
    {"eof", eof},
    {"h01_sha256_vectors", h01_sha256_vectors},
    {"h01_journal_every_step", h01_journal_every_step},
    {"h01_journal_torn_write", h01_journal_torn_write},
    {"h01_journal_refused", h01_journal_refused},
    {"h01_plan_after_checkpoint", h01_plan_after_checkpoint},
    {"h01_plan_names_final_write", h01_plan_names_final_write},
    {"h01_finish_requires_terminal_journal", h01_finish_requires_terminal_journal},
    {"h01_finish_refuses_mid_restore", h01_finish_refuses_mid_restore},
    {"h01_finish_wrong_digest", h01_finish_wrong_digest},
    {"h01_commit_torn_write", h01_commit_torn_write},
    {"h01_commit_untouched_head", h01_commit_untouched_head},
#ifdef B01_INJECT_SHORT_READ
    {"short_read", [] {
         Image image;
         seedChain(image);
         readsBeforeShort = 3;  // a late preflight read, after valid records
         rejected(image);
         require(readsBeforeShort == -1, "short read reached");
     }},
#endif
};
}  // namespace recovery_test

int main() {
    unsigned passed = 0;
    for (const auto& [name, test] : recovery_test::kTests) {
        try {
            test();
            std::cout << "PASS " << name << '\n';
            ++passed;
        } catch (const std::exception& e) {
            std::cout << "FAIL " << name << ": " << e.what() << '\n';
        }
    }
    const unsigned total = std::size(recovery_test::kTests);
    std::cout << passed << '/' << total << " recovery tests passed\n";
    return passed == total ? 0 : 1;
}
