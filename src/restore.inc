/*
 * Copyright (C) 2018 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Extracted from lines 436-796 of AOSP platform/system/vold Checkpoint.cpp
 * at 5caf840c13bf9939fbfa3ae12e8d8523d349ca78 (upstream/README.md) and then
 * modified by Telosnex for the dm-bow recovery helper (NOTICE.md). Changes
 * are not marked line by line: use `git diff` against upstream/Checkpoint.cpp.
 */
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

namespace {
const int kSectorSize = 512;
constexpr uint32_t kRestoreBlockSize = 4096;
// Format 2.0 (B09): every BOW page carries a tag and CRC in its last eight
// bytes, and an unverifiable entry is marked by a flag, not by a zero CRC.
// Checkpoints ship only on newly provisioned cards, so 1.0 logs are refused.
constexpr uint16_t kLogVersion = 0x0300;
constexpr uint32_t kRestoreBlockSectors = kRestoreBlockSize / kSectorSize;

typedef uint64_t sector_t;

struct log_entry {
    sector_t source;  // in sectors of size kSectorSize
    sector_t dest;    // in sectors of size kSectorSize
    uint32_t size;    // in bytes
    uint32_t checksum;
} __attribute__((packed));

// Format 3.0 (D13). head_seq counts the driver's head writes; mirror is the
// sector of the head mirror block, which holds the same head. A torn block 0
// is repaired from the mirror (tornHeadMirror).
struct log_sector_v3 {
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

// MAGIC is BOW in ascii
const int kMagic = 0x00574f42;
// Partially restored MAGIC is WOB in ascii
const int kPartialRestoreMagic = 0x00424f57;

void crc32(const void* data, size_t n_bytes, uint32_t* crc) {
    static uint32_t table[0x100] = {
        0x00000000, 0x77073096, 0xEE0E612C, 0x990951BA, 0x076DC419, 0x706AF48F, 0xE963A535,
        0x9E6495A3, 0x0EDB8832, 0x79DCB8A4, 0xE0D5E91E, 0x97D2D988, 0x09B64C2B, 0x7EB17CBD,
        0xE7B82D07, 0x90BF1D91, 0x1DB71064, 0x6AB020F2, 0xF3B97148, 0x84BE41DE, 0x1ADAD47D,
        0x6DDDE4EB, 0xF4D4B551, 0x83D385C7, 0x136C9856, 0x646BA8C0, 0xFD62F97A, 0x8A65C9EC,
        0x14015C4F, 0x63066CD9, 0xFA0F3D63, 0x8D080DF5, 0x3B6E20C8, 0x4C69105E, 0xD56041E4,
        0xA2677172, 0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B, 0x35B5A8FA, 0x42B2986C,
        0xDBBBC9D6, 0xACBCF940, 0x32D86CE3, 0x45DF5C75, 0xDCD60DCF, 0xABD13D59, 0x26D930AC,
        0x51DE003A, 0xC8D75180, 0xBFD06116, 0x21B4F4B5, 0x56B3C423, 0xCFBA9599, 0xB8BDA50F,
        0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11, 0xC1611DAB,
        0xB6662D3D,

        0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F, 0x9FBFE4A5,
        0xE8B8D433, 0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818, 0x7F6A0DBB, 0x086D3D2D,
        0x91646C97, 0xE6635C01, 0x6B6B51F4, 0x1C6C6162, 0x856530D8, 0xF262004E, 0x6C0695ED,
        0x1B01A57B, 0x8208F4C1, 0xF50FC457, 0x65B0D9C6, 0x12B7E950, 0x8BBEB8EA, 0xFCB9887C,
        0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65, 0x4DB26158, 0x3AB551CE, 0xA3BC0074,
        0xD4BB30E2, 0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4FB, 0x4369E96A, 0x346ED9FC,
        0xAD678846, 0xDA60B8D0, 0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7CC9, 0x5005713C,
        0x270241AA, 0xBE0B1010, 0xC90C2086, 0x5768B525, 0x206F85B3, 0xB966D409, 0xCE61E49F,
        0x5EDEF90E, 0x29D9C998, 0xB0D09822, 0xC7D7A8B4, 0x59B33D17, 0x2EB40D81, 0xB7BD5C3B,
        0xC0BA6CAD,

        0xEDB88320, 0x9ABFB3B6, 0x03B6E20C, 0x74B1D29A, 0xEAD54739, 0x9DD277AF, 0x04DB2615,
        0x73DC1683, 0xE3630B12, 0x94643B84, 0x0D6D6A3E, 0x7A6A5AA8, 0xE40ECF0B, 0x9309FF9D,
        0x0A00AE27, 0x7D079EB1, 0xF00F9344, 0x8708A3D2, 0x1E01F268, 0x6906C2FE, 0xF762575D,
        0x806567CB, 0x196C3671, 0x6E6B06E7, 0xFED41B76, 0x89D32BE0, 0x10DA7A5A, 0x67DD4ACC,
        0xF9B9DF6F, 0x8EBEEFF9, 0x17B7BE43, 0x60B08ED5, 0xD6D6A3E8, 0xA1D1937E, 0x38D8C2C4,
        0x4FDFF252, 0xD1BB67F1, 0xA6BC5767, 0x3FB506DD, 0x48B2364B, 0xD80D2BDA, 0xAF0A1B4C,
        0x36034AF6, 0x41047A60, 0xDF60EFC3, 0xA867DF55, 0x316E8EEF, 0x4669BE79, 0xCB61B38C,
        0xBC66831A, 0x256FD2A0, 0x5268E236, 0xCC0C7795, 0xBB0B4703, 0x220216B9, 0x5505262F,
        0xC5BA3BBE, 0xB2BD0B28, 0x2BB45A92, 0x5CB36A04, 0xC2D7FFA7, 0xB5D0CF31, 0x2CD99E8B,
        0x5BDEAE1D,

        0x9B64C2B0, 0xEC63F226, 0x756AA39C, 0x026D930A, 0x9C0906A9, 0xEB0E363F, 0x72076785,
        0x05005713, 0x95BF4A82, 0xE2B87A14, 0x7BB12BAE, 0x0CB61B38, 0x92D28E9B, 0xE5D5BE0D,
        0x7CDCEFB7, 0x0BDBDF21, 0x86D3D2D4, 0xF1D4E242, 0x68DDB3F8, 0x1FDA836E, 0x81BE16CD,
        0xF6B9265B, 0x6FB077E1, 0x18B74777, 0x88085AE6, 0xFF0F6A70, 0x66063BCA, 0x11010B5C,
        0x8F659EFF, 0xF862AE69, 0x616BFFD3, 0x166CCF45, 0xA00AE278, 0xD70DD2EE, 0x4E048354,
        0x3903B3C2, 0xA7672661, 0xD06016F7, 0x4969474D, 0x3E6E77DB, 0xAED16A4A, 0xD9D65ADC,
        0x40DF0B66, 0x37D83BF0, 0xA9BCAE53, 0xDEBB9EC5, 0x47B2CF7F, 0x30B5FFE9, 0xBDBDF21C,
        0xCABAC28A, 0x53B39330, 0x24B4A3A6, 0xBAD03605, 0xCDD70693, 0x54DE5729, 0x23D967BF,
        0xB3667A2E, 0xC4614AB8, 0x5D681B02, 0x2A6F2B94, 0xB40BBE37, 0xC30C8EA1, 0x5A05DF1B,
        0x2D02EF8D};

    for (size_t i = 0; i < n_bytes; ++i) {
        *crc ^= ((uint8_t*)data)[i];
        *crc = table[(uint8_t)*crc] ^ *crc >> 8;
    }
}

// The last eight bytes of every log page hold a tag and a CRC of the rest of
// the page (crc32 seeded with ~0, no final xor; the kernel's crc32_le). dm-bow
// writes "BOW2" on each fresh page. Recovery rewrites progress pages as WOB
// with "WOB1". The tag tells which writer sealed the page, so a fresh head
// with a stray progress seal (or the reverse) is refused.
constexpr uint32_t kPartialTag = 0x31424f57;  // "WOB1"
constexpr uint32_t kHeadTag = 0x32574f42;     // "BOW2"
// Entry sizes are whole blocks, so the low bits of the size field are flags.
constexpr uint32_t kEntryFlagMask = kRestoreBlockSize - 1;
// The entry copies a block whose data may change after the copy (the live
// first block that moved). Its CRC is not recorded and must be zero.
constexpr uint32_t kEntryUnchecked = 1;
constexpr size_t kLogEntries = (kRestoreBlockSize - sizeof(log_sector_v3)) / sizeof(log_entry);
constexpr size_t kPartialTagOffset = kRestoreBlockSize - 2 * sizeof(uint32_t);
constexpr size_t kPartialCRCOffset = kRestoreBlockSize - sizeof(uint32_t);
static_assert(kPartialTagOffset >= sizeof(log_sector_v3) + kLogEntries * sizeof(log_entry));

uint32_t readLogWord(const char* data) {
    uint32_t word;
    memcpy(&word, data, sizeof(word));
    return word;
}

uint32_t pageCRC(const std::vector<char>& page) {
    uint32_t checksum = UINT32_MAX;
    crc32(page.data(), kPartialCRCOffset, &checksum);
    return checksum;
}

void sealPartialLog(std::vector<char>& page) {
    reinterpret_cast<log_sector_v3*>(page.data())->magic = kPartialRestoreMagic;
    memcpy(page.data() + kPartialTagOffset, &kPartialTag, sizeof(kPartialTag));
    const uint32_t checksum = pageCRC(page);
    memcpy(page.data() + kPartialCRCOffset, &checksum, sizeof(checksum));
}

bool validLogMarker(const std::vector<char>& page, bool allowPartial) {
    const uint32_t magic = readLogWord(page.data());
    const uint32_t tag = readLogWord(page.data() + kPartialTagOffset);
    const uint32_t checksum = readLogWord(page.data() + kPartialCRCOffset);
    if (checksum != pageCRC(page)) return false;
    if (magic == kMagic) return tag == kHeadTag;
    return magic == kPartialRestoreMagic && allowPartial && tag == kPartialTag;
}

// A map of relocations.
// The map must be initialized so that relocations[0] = 0
// During restore, we replay the log records in reverse, copying from dest to
// source
// To validate, we must be able to read the 'dest' sectors as though they had
// been copied but without actually copying. This map represents how the sectors
// would have been moved. To read a sector s, find the index <= s and read
// relocations[index] + s - index
typedef std::map<sector_t, sector_t> Relocations;

void relocate(Relocations& relocations, sector_t dest, sector_t source, int count) {
    // Find first one we're equal to or greater than
    auto s = --relocations.upper_bound(source);

    // Take slice
    Relocations slice;
    slice[dest] = source - s->first + s->second;
    ++s;

    // Add rest of elements
    for (; s != relocations.end() && s->first < source + count; ++s)
        slice[dest - source + s->first] = s->second;

    // Split range at end of dest
    auto dest_end = --relocations.upper_bound(dest + count);
    relocations[dest + count] = dest + count - dest_end->first + dest_end->second;

    // Remove all elements in [dest, dest + count)
    relocations.erase(relocations.lower_bound(dest), relocations.lower_bound(dest + count));

    // Add new elements
    relocations.insert(slice.begin(), slice.end());
}

void writeRestoreExtent(int device_fd, sector_t sector, const char* data, uint32_t size) {
    const off64_t offset = sector * kSectorSize;
    const off64_t actual = lseek64(device_fd, offset, SEEK_SET);
    if (actual != offset) {
        if (actual >= 0) errno = EIO;
        ioFailure();
    }
    while (size != 0) {
        // Linux caps a single write below INT_MAX, even for valid extents.
        constexpr uint32_t kWriteChunk = 1024 * 1024;
        const uint32_t chunk = std::min(size, kWriteChunk);
        const ssize_t written = write(device_fd, data, chunk);
        if (written != static_cast<ssize_t>(chunk)) {
            if (written >= 0) errno = EIO;
            ioFailure();
        }
        data += chunk;
        size -= chunk;
    }
}

// H01: durable copy of every head page written to block 0 (see H01.md).
// Two slots, each 8192 bytes: the 4096-byte page at slot offset 0 and a
// 16-byte trailer at offset 4096 (magic "SCR1", step, reserved 0, CRC32 of
// the page and the first 12 trailer bytes). The page is written and flushed
// before block 0 is written, so a torn block 0 always has a valid copy of the
// page it was becoming. The trailer is written last, so a torn journal write
// leaves its slot invalid and the other slot (the previous step) valid.
constexpr size_t kJournalSlotBytes = 2 * kRestoreBlockSize;
constexpr size_t kJournalTrailerOffset = kRestoreBlockSize;
constexpr size_t kJournalSize = 2 * kJournalSlotBytes;
constexpr uint32_t kJournalMagic = 0x31524353;  // "SCR1"

struct Journal {
    int fd = -1;
    uint32_t step = 0;  // newest durable step
};

// Closes the journal descriptor when the restore returns.
struct JournalGuard {
    int fd;
    ~JournalGuard() {
        if (fd >= 0) close(fd);
    }
};

uint32_t journalCRC(const char* page, uint32_t step) {
    uint32_t crc = UINT32_MAX;
    crc32(page, kRestoreBlockSize, &crc);
    const uint32_t tail[3] = {kJournalMagic, step, 0};
    crc32(tail, sizeof(tail), &crc);
    return crc;
}

// Opens the journal and checks its size. Read-only for finish checks.
Status openJournal(const std::string& path, bool writable, Journal& j) {
    j.fd = open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (j.fd < 0) return error(26, "Journal cannot be opened: " + path);
    struct stat st;
    if (fstat(j.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != static_cast<off_t>(kJournalSize)) {
        close(j.fd);
        j.fd = -1;
        return error(26, "Journal is not a regular file of the right size: " + path);
    }
    return Status::ok();
}

struct JournalSlot {
    std::vector<char> page = std::vector<char>(kRestoreBlockSize);
    uint32_t step = 0;  // zero means the slot is empty or torn
};

// An I/O error is not a torn slot. Using the older slot after an unreadable
// newer slot could replay entries whose backups have already changed.
bool journalRead(int fd, unsigned slot, JournalSlot& copy) {
    const off_t base = static_cast<off_t>(slot) * kJournalSlotBytes;
    uint32_t t[4];
    if (pread(fd, copy.page.data(), kRestoreBlockSize, base) != kRestoreBlockSize ||
        pread(fd, t, sizeof(t), base + kJournalTrailerOffset) != sizeof(t)) return false;
    if (t[0] == kJournalMagic && t[1] != 0 && t[1] % 2 == slot && t[2] == 0 &&
        t[3] == journalCRC(copy.page.data(), t[1])) copy.step = t[1];
    return true;
}

// Make `page` the durable copy of the next block-0 write. The page goes into
// the slot that does not hold the newest step, flushed; then the trailer, flushed.
void journalWrite(Journal& j, const char* page) {
    if (j.step == UINT32_MAX) {
        errno = EOVERFLOW;
        ioFailure();
    }
    const uint32_t step = j.step + 1;
    const off_t base = static_cast<off_t>(step % 2) * kJournalSlotBytes;
    if (pwrite(j.fd, page, kRestoreBlockSize, base) != static_cast<ssize_t>(kRestoreBlockSize)) ioFailure();
    if (fsync(j.fd) != 0) ioFailure();
    const uint32_t t[4] = {kJournalMagic, step, 0, journalCRC(page, step)};
    if (pwrite(j.fd, t, sizeof(t), base + kJournalTrailerOffset) != static_cast<ssize_t>(sizeof(t))) ioFailure();
    if (fsync(j.fd) != 0) ioFailure();
    j.step = step;
}

// A fresh restore invalidates both slots, so an old copy cannot win.
void journalClear(Journal& j) {
    const uint32_t zero[4] = {0, 0, 0, 0};
    for (unsigned slot = 0; slot < 2; ++slot) {
        const off_t base = static_cast<off_t>(slot) * kJournalSlotBytes + kJournalTrailerOffset;
        if (pwrite(j.fd, zero, sizeof(zero), base) != static_cast<ssize_t>(sizeof(zero))) ioFailure();
    }
    if (fsync(j.fd) != 0) ioFailure();
    j.step = 0;
}

// Backups read since the last durable cursor, as sector extents [first, end).
// After a cut, replay restarts at that cursor and reads each of these
// backups again, so none of them may change until a newer cursor is durable.
struct ReplayReads {
    std::vector<std::pair<sector_t, sector_t>> extents;
    bool cursorWritten = false;
    Journal* journal = nullptr;  // set when a journal is given (H01)

    bool overlaps(sector_t first, sector_t end) const {
        for (const auto& e : extents) {
            if (first < e.second && e.first < end) return true;
        }
        return false;
    }
};

// Make the restored data so far durable, then the cursor naming `index` as
// the next entry to replay, before anything that the old cursor still needs
// can change.
void writeReplayCursor(int device_fd, std::vector<char>& ls_buffer, uint32_t index,
                       ReplayReads& reads) {
    log_sector_v3& ls = *reinterpret_cast<log_sector_v3*>(ls_buffer.data());
    if (fsync(device_fd) != 0) ioFailure();
    ls.count = index + 1;
    sealPartialLog(ls_buffer);
    if (reads.journal) journalWrite(*reads.journal, ls_buffer.data());
    writeRestoreExtent(device_fd, 0, ls_buffer.data(), ls.block_size);
    if (fsync(device_fd) != 0) ioFailure();
    reads.extents.clear();
    reads.cursorWritten = true;
}

// Restore from dest to source. The durable cursor (`count = index + 1`) names
// the next entry to replay. A cut replays every entry from that cursor again,
// in the same order, so their restored bytes repeat exactly as long as none of
// their backups changed. Publish a new cursor only when this entry's target
// overlaps a backup read since the last cursor (F01), and once at the start
// of each run so an interrupted restore always leaves a partial marker.
// Entry zero replaces the head with the older page or the original
// filesystem block, so earlier writes must be stable even for disjoint ranges.
void restoreSector(int device_fd, std::vector<char>& ls_buffer, log_entry* le, uint32_t size,
                   std::vector<char>& buffer, ReplayReads& reads) {
    log_sector_v3& ls = *reinterpret_cast<log_sector_v3*>(ls_buffer.data());
    const uint32_t index = le - reinterpret_cast<log_entry*>(ls_buffer.data() + ls.header_size);
    const sector_t source = le->source;
    const sector_t dest = le->dest;
    const sector_t length = size / kSectorSize;

    if (!reads.cursorWritten || reads.overlaps(source, source + length)) {
        writeReplayCursor(device_fd, ls_buffer, index, reads);
    }
    reads.extents.emplace_back(dest, dest + length);

    if (index == 0) {
        // The link drops this page's cursor: persist every restored write first.
        if (fsync(device_fd) != 0) ioFailure();
        if (ls.sequence != 0) {
            log_sector_v3* next = reinterpret_cast<log_sector_v3*>(buffer.data());
            if (next->magic == kMagic) {
                sealPartialLog(buffer);
            }
        }
    }

    // Any write that covers block 0 (only the link's final write) is journaled.
    if (source == 0 && reads.journal) journalWrite(*reads.journal, buffer.data());
    writeRestoreExtent(device_fd, le->source, buffer.data(), size);
    if (index == 0) {
        // The older page (or the original block zero) is now the cursor.
        if (fsync(device_fd) != 0) ioFailure();
        reads.extents.clear();
    }
}

// Only a quiescent, unmounted volume may be recovered. A regular file is
// supported for host tests; real block devices need BLKGETSIZE64, not st_size.
bool recoverySize(int fd, uint64_t* bytes) {
    struct stat st;
    if (fstat(fd, &st) != 0) return false;
    if (S_ISBLK(st.st_mode)) return ioctl(fd, BLKGETSIZE64, bytes) == 0;
    if (!S_ISREG(st.st_mode) || st.st_size < 0) return false;
    *bytes = st.st_size;
    return true;
}

bool extentFits(sector_t sector, uint32_t size, sector_t sectors) {
    return size >= kRestoreBlockSize && size % kRestoreBlockSize == 0 &&
           sector % kRestoreBlockSectors == 0 && sector < sectors &&
           size / kSectorSize <= sectors - sector;
}

// Short reads are failures, not progress. Chunk reads to stay below Linux's
// maximum single-transfer size. Device bounds are checked before this call.
bool readRecovery(int fd, sector_t sector, char* buffer, uint32_t size) {
    const off64_t offset = sector * kSectorSize;
    if (lseek64(fd, offset, SEEK_SET) != offset) return false;
    while (size != 0) {
        constexpr uint32_t kReadChunk = 1024 * 1024;
        const uint32_t chunk = std::min(size, kReadChunk);
        if (read(fd, buffer, chunk) != static_cast<ssize_t>(chunk)) return false;
        buffer += chunk;
        size -= chunk;
    }
    return true;
}

bool readRelocatedBlock(int fd, const Relocations& relocations, sector_t sector, sector_t sectors,
                        char* data) {
    const auto range = std::prev(relocations.upper_bound(sector));
    const sector_t physical = range->second + (sector - range->first);
    return extentFits(physical, kRestoreBlockSize, sectors) &&
           readRecovery(fd, physical, data, kRestoreBlockSize);
}

// The mirror is flushed before block 0. A torn primary can retain either
// version of its first sector. If the mirror moved, both addresses still
// hold the respective version: the old block cannot be reused until block
// 0 is durable. At the same address the mirror may be one step ahead.
bool validGeometry(const log_sector_v3& h, sector_t sectors) {
    return h.header_version == kLogVersion && h.header_size == sizeof(h) &&
           h.block_size == kRestoreBlockSize && h.count != 0 && h.count <= kLogEntries &&
           h.sector0 != 0 && extentFits(h.sector0, kRestoreBlockSize, sectors);
}

bool readHeadMirror(int fd, sector_t sectors, const std::vector<char>& head,
                    std::vector<char>& mirror) {
    const auto& h = *reinterpret_cast<const log_sector_v3*>(head.data());
    if (!validGeometry(h, sectors) || h.head_seq == 0 || h.mirror == 0 ||
        h.mirror == h.sector0 || !extentFits(h.mirror, kRestoreBlockSize, sectors) ||
        !readRecovery(fd, h.mirror, mirror.data(), kRestoreBlockSize) ||
        !validLogMarker(mirror, false)) return false;

    const auto& m = *reinterpret_cast<const log_sector_v3*>(mirror.data());
    return validGeometry(m, sectors) && m.mirror == h.mirror && m.mirror != m.sector0 &&
           (m.head_seq == h.head_seq
                ? std::memcmp(head.data(), mirror.data(), kSectorSize) == 0
                : m.head_seq > h.head_seq && m.head_seq - h.head_seq == 1);
}

bool isSectorMix(const std::vector<char>& head, const std::vector<char>& old,
                 const std::vector<char>& next) {
    for (size_t offset = 0; offset < kRestoreBlockSize; offset += kSectorSize) {
        if (std::memcmp(head.data() + offset, old.data() + offset, kSectorSize) != 0 &&
            std::memcmp(head.data() + offset, next.data() + offset, kSectorSize) != 0) {
            return false;
        }
    }
    return true;
}

bool isTornCursor(const std::vector<char>& head, const JournalSlot& old, const JournalSlot& last) {
    if (last.step == 1) {
        // The first cursor only changes the magic and seal. Non-first
        // sectors could still contain pieces of a torn driver primary that
        // we selected from its mirror instead of publishing separately.
        auto start = last.page;
        if (readLogWord(head.data()) == kMagic) memcpy(start.data(), &kMagic, sizeof(kMagic));
        return std::memcmp(head.data(), start.data(), kSectorSize) == 0;
    }
    return old.step != 0 && last.step - old.step == 1 && validLogMarker(old.page, true) &&
           readLogWord(old.page.data()) == kPartialRestoreMagic && isSectorMix(head, old.page, last.page);
}

// A raw journal page can only be the very last write. Prove that the older
// slot is its preceding cursor, the page is the still-present final backup,
// and block zero consists of sectors from those two versions. The journal is
// reused across trials; its CRC alone is not authority to overwrite block 0.
bool isTornFinal(int fd, sector_t sectors, const std::vector<char>& head,
                 const JournalSlot& old, const JournalSlot& last) {
    if (old.step == 0 || last.step - old.step != 1 || !validLogMarker(old.page, true) ||
        readLogWord(old.page.data()) != kPartialRestoreMagic || head == last.page) return false;
    const auto& h = *reinterpret_cast<const log_sector_v3*>(old.page.data());
    if (!validGeometry(h, sectors) || h.sequence != 0) return false;
    const auto& le = *reinterpret_cast<const log_entry*>(old.page.data() + h.header_size);
    if (le.source != 0 || le.dest == 0 || le.size != kRestoreBlockSize ||
        !extentFits(le.dest, le.size, sectors)) return false;
    uint32_t checksum = 0;
    crc32(last.page.data(), last.page.size(), &checksum);
    if (checksum != le.checksum) return false;
    if (!isSectorMix(head, old.page, last.page)) return false;
    std::vector<char> saved(kRestoreBlockSize);
    return readRecovery(fd, le.dest, saved.data(), kRestoreBlockSize) && saved == last.page;
}

// SHA-256 (FIPS 180-4) for the block-0 digest that boot keeps in trial_meta
// (H01). Only used on whole buffers of known size.
constexpr uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

void sha256Compress(uint32_t* h, const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 |
               uint32_t(p[4 * i + 2]) << 8 | uint32_t(p[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = k + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + maj;
        k = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

// Lowercase hex SHA-256 of `n` bytes.
std::string sha256Hex(const char* data, size_t n) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const unsigned char* msg = reinterpret_cast<const unsigned char*>(data);
    const size_t full = n / 64 * 64;
    for (size_t off = 0; off < full; off += 64) sha256Compress(h, msg + off);
    unsigned char tail[128] = {};
    const size_t rem = n - full;
    memcpy(tail, msg + full, rem);
    tail[rem] = 0x80;
    const size_t tailLen = rem + 9 <= 64 ? 64 : 128;
    const uint64_t bits = uint64_t(n) * 8;
    for (int i = 0; i < 8; ++i) tail[tailLen - 1 - i] = static_cast<unsigned char>(bits >> (8 * i));
    sha256Compress(h, tail);
    if (tailLen == 128) sha256Compress(h, tail + 64);
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    for (uint32_t word : h)
        for (int shift = 28; shift >= 0; shift -= 4) out += kHex[(word >> shift) & 0xf];
    return out;
}

bool validDigest(const std::string& s) {
    if (s.size() != 64) return false;
    for (char ch : s)
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    return true;
}

}  // namespace

// The final block-0 write of a restore (H01): the saved copy and its digest.
struct RestorePlan {
    sector_t sector = 0;
    std::string digest;
};

// plan != nullptr: validate and fill the plan using a read-only device fd.
Status restoreCore(int device_fd, int restore_limit, RestorePlan* plan,
                   const std::string& journalPath) {
    uint64_t bytes;
    if (!recoverySize(device_fd, &bytes) || bytes < kRestoreBlockSize ||
        bytes > INT64_MAX || bytes % kRestoreBlockSize != 0) {
        return error(EINVAL, "Invalid recovery device size");
    }
    const sector_t sectors = bytes / kSectorSize;
    std::vector<char> ls_buffer(kRestoreBlockSize);
    std::vector<char> buffer(kRestoreBlockSize);
    uint32_t largestEntry = kRestoreBlockSize;
    uint32_t firstSequence = 0;
    unsigned int restore_count = 0;
    ReplayReads replayReads;

    // Select the starting page in memory. Do not publish a repair or clear
    // the journal until the full remaining chain and its backups validate.
    Journal journal;
    JournalGuard journalGuard{-1};
    if (!plan && !journalPath.empty()) {
        const Status opened = openJournal(journalPath, true, journal);
        if (!opened.isOk()) return opened;
        journalGuard.fd = journal.fd;
        replayReads.journal = &journal;
    }
    std::vector<char> head(kRestoreBlockSize);
    if (!readRecovery(device_fd, 0, head.data(), kRestoreBlockSize)) {
        return error(EINVAL, "Failed to read log sector");
    }
    bool fresh = false;
    bool repairCursor = false;
    if (validLogMarker(head, true)) {
        fresh = readLogWord(head.data()) == kMagic;
    } else {
        const uint32_t magic = readLogWord(head.data());
        std::vector<char> mirror(kRestoreBlockSize);
        if (magic == kMagic && readHeadMirror(device_fd, sectors, head, mirror)) {
            head.swap(mirror);
            fresh = true;
        }
    }
    if (replayReads.journal && !fresh) {
        JournalSlot slots[2];
        if (!journalRead(journal.fd, 0, slots[0]) || !journalRead(journal.fd, 1, slots[1])) {
            return error(EIO, "Cannot read restore journal");
        }
        const JournalSlot& last = slots[slots[0].step < slots[1].step];
        const JournalSlot& old = slots[1 - (last.step % 2)];
        journal.step = last.step;
        if (!validLogMarker(head, true) && last.step != 0) {
            if (readLogWord(last.page.data()) == kPartialRestoreMagic &&
                validLogMarker(last.page, true) && isTornCursor(head, old, last)) {
                head = last.page;
                repairCursor = true;
            } else if (readLogWord(last.page.data()) != kMagic &&
                       readLogWord(last.page.data()) != kPartialRestoreMagic &&
                       isTornFinal(device_fd, sectors, head, old, last)) {
                writeRestoreExtent(device_fd, 0, last.page.data(), kRestoreBlockSize);
                if (fsync(device_fd) != 0) ioFailure();
                return Status::ok();
            }
        }
    }

    // Always simulate every remaining copy, including when the head is a
    // partial marker. No write may occur until all links and data are checked.
    for (bool validating : {true, false}) {
        Relocations relocations{{0, 0}};
        bool firstPage = true;
        uint32_t sequence = firstSequence;
        for (;;) {
            bool readOk;
            if (firstPage) {
                ls_buffer = head;
                readOk = true;
            } else {
                readOk = validating
                        ? readRelocatedBlock(device_fd, relocations, 0, sectors, ls_buffer.data())
                        : readRecovery(device_fd, 0, ls_buffer.data(), kRestoreBlockSize);
            }
            if (!readOk) return error(EINVAL, "Failed to read log sector");
            const auto& ls = *reinterpret_cast<const log_sector_v3*>(ls_buffer.data());
            if ((ls.magic == kMagic || ls.magic == kPartialRestoreMagic) &&
                ls.header_version != kLogVersion) {
                return error(EINVAL, "Unsupported log format version");
            }
            if (!validLogMarker(ls_buffer, firstPage || !validating)) {
                return error(EINVAL, "Invalid log marker");
            }
            if (!firstPage && !validating && ls.magic != kPartialRestoreMagic) {
                return error(EINVAL, "Expected a partial log marker after replay");
            }
            if (!validGeometry(ls, sectors)) return error(EINVAL, "Invalid log header");
            if (firstPage && validating) {
                if (ls.sequence >= bytes / kRestoreBlockSize) {
                    return error(EINVAL, "Too many log sectors");
                }
                firstSequence = sequence = ls.sequence;
            }
            if (ls.sequence != sequence) return error(EINVAL, "Wrong log sector sequence");

            auto* entries = reinterpret_cast<log_entry*>(ls_buffer.data() + ls.header_size);
            for (uint32_t index = ls.count; index-- != 0;) {
                auto& le = entries[index];
                const uint32_t size = le.size & ~kEntryFlagMask;
                const uint32_t flags = le.size & kEntryFlagMask;
                const sector_t length = size / kSectorSize;
                const bool link = index == 0;
                const bool unchecked = flags == kEntryUnchecked;
                if (!extentFits(le.source, size, sectors) ||
                    !extentFits(le.dest, size, sectors) || le.dest == 0 ||
                    (link ? (le.source != 0 || size != kRestoreBlockSize) : le.source == 0) ||
                    (le.source < le.dest + length && le.dest < le.source + length)) {
                    return error(EINVAL, "Invalid log entry extent");
                }
                // Only a one-block, non-link entry may skip its CRC, and it
                // must say so with the flag and a zero CRC field.
                if ((flags != 0 && !unchecked) ||
                    (unchecked && (link || size != kRestoreBlockSize || le.checksum != 0))) {
                    return error(EINVAL, "Invalid log entry flags");
                }

                uint32_t checksum = le.source / kRestoreBlockSectors;
                if (validating) {
                    for (uint32_t i = 0; i < size; i += kRestoreBlockSize) {
                        if (!readRelocatedBlock(device_fd, relocations, le.dest + i / kSectorSize,
                                                sectors, buffer.data())) {
                            return error(EINVAL, "Failed to read sector");
                        }
                        crc32(buffer.data(), kRestoreBlockSize, &checksum);
                    }
                    largestEntry = std::max(largestEntry, size);
                } else {
                    // Never allocate a larger replay buffer than preflight found.
                    if (size > largestEntry) return error(EINVAL, "Log entry changed after validation");
                    buffer.resize(size);
                    if (!readRecovery(device_fd, le.dest, buffer.data(), size)) {
                        return error(EINVAL, "Failed to read sector");
                    }
                    crc32(buffer.data(), buffer.size(), &checksum);
                }

                // Zero is an ordinary CRC value. Only the flag skips the check.
                if (!unchecked && checksum != le.checksum) {
                    return error(EINVAL, "Checksums don't match");
                }
                if (link) {
                    const uint32_t nextMagic = readLogWord(buffer.data());
                    if (sequence != 0 ? nextMagic != kMagic
                                      : (nextMagic == kMagic || nextMagic == kPartialRestoreMagic)) {
                        return error(EINVAL, "Missing or unexpected log sector link");
                    }
                }

                if (validating && link && sequence == 0 && plan) {
                    // This is the final block-0 write: the link copies the saved block zero.
                    plan->sector = le.dest;
                    plan->digest = sha256Hex(buffer.data(), kRestoreBlockSize);
                }
                if (validating) {
                    relocate(relocations, le.source, le.dest, length);
                } else {
                    restoreSector(device_fd, ls_buffer, &le, size, buffer, replayReads);
                    ++restore_count;
                    if (restore_limit > 0 && restore_count >= static_cast<unsigned>(restore_limit)) {
                        return error(EAGAIN, "Hit the test limit");
                    }
                }
            }
            if (sequence == 0) break;
            --sequence;
            firstPage = false;
        }
        if (validating && plan) return Status::ok();
        if (validating) {
            try {
                buffer.reserve(largestEntry);
            } catch (const std::bad_alloc&) {
                return error(ENOMEM, "Cannot allocate replay buffer");
            }
            if (replayReads.journal && fresh) journalClear(journal);
            if (repairCursor) {
                // Reuse the already-durable journal page. Writing a new slot
                // before repairing would discard the older page that proves
                // which sectors are legitimate if this repair also tears.
                writeRestoreExtent(device_fd, 0, head.data(), kRestoreBlockSize);
                if (fsync(device_fd) != 0) ioFailure();
                replayReads.cursorWritten = true;
            }
        }
    }
    return Status::ok();
}

// VM/test entry points. The CLI already owns a checked, exclusive fd, so it
// calls restoreCore on that same fd instead of reopening the pathname.
[[maybe_unused]] Status cp_restoreCheckpointJ(const std::string& blockDevice, int restore_limit,
                                               const std::string& journalPath) {
    base::unique_fd fd(open(blockDevice.c_str(), O_RDWR | O_CLOEXEC));
    if (fd < 0) return error("Cannot open " + blockDevice);
    return restoreCore(fd, restore_limit, nullptr, journalPath);
}

[[maybe_unused]] Status cp_restoreCheckpoint(const std::string& blockDevice, int restore_limit) {
    return cp_restoreCheckpointJ(blockDevice, restore_limit, "");
}

[[maybe_unused]] Status cp_planRestore(const std::string& blockDevice, RestorePlan* plan) {
    base::unique_fd fd(open(blockDevice.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd < 0) return error("Cannot open " + blockDevice);
    return restoreCore(fd, 0, plan, "");
}

// Mode for cp_finishBlock0: the restore's final write needs a stage check,
// the commit's write does not (see H01.md).
enum class FinishMode { RestoreFinal, Commit };

// Write the saved copy at `sector` to block 0 when its digest matches. Exit
// codes (mapped in bow-recover): 0 block 0 has the digest, now or already;
// 24 refused (not a final-stage state); 25 the saved copy has a different
// digest; 5 I/O; 64 bad arguments.
Status cp_finishBlock0(int fd, sector_t sector, const std::string& digest, FinishMode mode,
                       int journalFd = -1) {
    if (!validDigest(digest)) return error(64, "bad digest");
    uint64_t bytes;
    if (!recoverySize(fd, &bytes) || bytes < kRestoreBlockSize || bytes > INT64_MAX ||
        bytes % kRestoreBlockSize != 0) {
        return error(EINVAL, "Invalid recovery device size");
    }
    const sector_t sectors = bytes / kSectorSize;
    if (sector == 0 || !extentFits(sector, kRestoreBlockSize, sectors)) return error(64, "bad sector");

    std::vector<char> saved(kRestoreBlockSize);
    std::vector<char> block0(kRestoreBlockSize);
    if (!readRecovery(fd, sector, saved.data(), kRestoreBlockSize)) return error(5, "read saved copy");
    if (sha256Hex(saved.data(), saved.size()) != digest) return error(25, "saved copy digest differs");
    if (!readRecovery(fd, 0, block0.data(), kRestoreBlockSize)) return error(5, "read block 0");
    if (sha256Hex(block0.data(), block0.size()) == digest) return Status::ok();

    if (mode == FinishMode::RestoreFinal) {
        // Finishing must not bypass a refusal by ordinary journal restore.
        // A sector matching the saved page does not by itself prove a final
        // tear. Require the complete mixture of the journal's last two pages.
        if (validLogMarker(block0, true) || journalFd < 0) {
            return error(24, "block 0 is not a proven torn final write");
        }
        JournalSlot slots[2];
        if (!journalRead(journalFd, 0, slots[0]) || !journalRead(journalFd, 1, slots[1])) {
            return error(EIO, "Cannot read restore journal");
        }
        const JournalSlot& last = slots[slots[0].step < slots[1].step];
        const JournalSlot& old = slots[1 - (last.step % 2)];
        if (last.page != saved || !isTornFinal(fd, sectors, block0, old, last) ||
            reinterpret_cast<const log_entry*>(old.page.data() + sizeof(log_sector_v3))->dest != sector) {
            return error(24, "block 0 is not a proven torn final write");
        }
    }

    writeRestoreExtent(fd, 0, saved.data(), kRestoreBlockSize);
    if (fsync(fd) != 0) return error(5, "flush block 0");
    if (!readRecovery(fd, 0, block0.data(), kRestoreBlockSize)) return error(5, "read back block 0");
    if (sha256Hex(block0.data(), block0.size()) != digest) return error(5, "block 0 read-back differs");
    return Status::ok();
}

[[maybe_unused]] Status cp_finishBlock0(const std::string& blockDevice, sector_t sector,
                                       const std::string& digest, FinishMode mode, int journalFd = -1) {
    base::unique_fd fd(open(blockDevice.c_str(), O_RDWR | O_CLOEXEC));
    if (fd < 0) return error(EIO, "Cannot open " + blockDevice);
    return cp_finishBlock0(fd, sector, digest, mode, journalFd);
}
