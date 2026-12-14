// SPDX-License-Identifier: Apache-2.0
// D13: a torn driver head in block 0 is repaired from the head mirror.
//
// The trial's head writes are built the way the driver makes them: data
// first, then the head to the mirror block (flushed), then the same head to
// block 0 (flushed). Every subset of 512-byte sectors is cut on block
// 0 and of the mirror, and recovery must give generation A (the original
// blocks 0..2) (strictly), or, for deliberately invalid fixtures, refuse (22) without writing.
// A plan never writes.
//
// Build (from bow/, like the other suites):
//   g++ -std=c++17 -O2 -Wall -Wextra recovery_test/d13_mirror.cpp -o /tmp/d13
#define main d13_b01_main
#include "recovery_test.cpp"
#undef main

namespace d13 {
using namespace recovery_test;
using Disk = std::array<Block, kImageBlocks>;

constexpr unsigned kSector = 512;
constexpr unsigned kLiveBlock = 6;  // live copy of block 0 (sector0)
constexpr unsigned kMirrorOld = 10; // mirror before the relocation
constexpr unsigned kMirrorNew = 11; // mirror after the relocation

Disk original() {
    Disk d;
    for (unsigned b = 0; b < kImageBlocks; ++b) d[b] = filled(b < 6 ? char('A' + b) : 'j');
    return d;
}

// One step of the trial: the data writes it makes, then an optional head write.
struct Phase {
    std::vector<std::pair<unsigned, char>> data;
    bool head = false;
    uint64_t seq = 0;
    unsigned mirror = 0;  // block number of the mirror this head names
    std::vector<log_entry> entries;
};

std::vector<Phase> trial() {
    const log_entry link = entry(0, 7, filled('A'));  // block 0 (original) -> block 7
    const log_entry e1 = entry(1, 8, filled('B'));    // block 1 -> block 8
    const log_entry e2 = entry(2, 9, filled('C'));    // block 2 -> block 9
    return {
        // P0: copy block 0 to the live block and to backup 7; head 1.
        {{{kLiveBlock, 'A'}, {7, 'A'}}, true, 1, kMirrorOld, {link}},
        // P1: copy block 1 to backup 8; head 2.
        {{{8, 'B'}}, true, 2, kMirrorOld, {link, e1}},
        // P2: ext4 writes block 0, which lands on the live copy (no head).
        {{{kLiveBlock, 'N'}}, false, 0, 0, {}},
        // P3: copy block 2 to backup 9; head 3.
        {{{9, 'C'}}, true, 3, kMirrorOld, {link, e1, e2}},
        // P4: ext4 writes block 2 after head 3 is durable (no head).
        {{{2, 'Q'}}, false, 0, 0, {}},
        // P5: the mirror moves to 11 (ext4 wanted old mirror block 10); head 4.
        {{}, true, 4, kMirrorNew, {link, e1, e2}},
        // P6: ext4 writes the old mirror block (no head).
        {{{kMirrorOld, 'Z'}}, false, 0, 0, {}},
    };
}

Block headBlock(const Phase& p) {
    Block data{};
    const Head header{kMagic, kVersion2, sizeof(Head), kBlock,
                      static_cast<uint32_t>(p.entries.size()), 0,
                      sector_t(kLiveBlock) * kSectorsPerBlock, p.seq,
                      sector_t(p.mirror) * kSectorsPerBlock};
    require(sizeof(header) + p.entries.size() * sizeof(log_entry) <= data.size(), "head size");
    memcpy(data.data(), &header, sizeof(header));
    std::copy_n(reinterpret_cast<const char*>(p.entries.data()), p.entries.size() * sizeof(log_entry),
                data.data() + sizeof(header));
    return sealed(data);
}

// A torn write lands exactly the sectors selected by mask.
Block torn(const Block& fresh, const Block& old, unsigned mask) {
    Block out = old;
    for (unsigned sector = 0; sector < kBlock / kSector; ++sector) {
        const unsigned offset = sector * kSector;
        if (mask & (1u << sector)) memcpy(out.data() + offset, fresh.data() + offset, kSector);
    }
    return out;
}

// The disk after phases [0, i) and the data writes of phase i (its head is not
// written yet).
Disk before(const std::vector<Phase>& phases, size_t i) {
    Disk d = original();
    for (size_t j = 0; j < i; ++j) {
        for (const auto& [block, fill] : phases[j].data) d[block] = filled(fill);
        if (phases[j].head) {
            const Block h = headBlock(phases[j]);
            d[phases[j].mirror] = h;  // mirror first, then block 0
            d[0] = h;
        }
    }
    for (const auto& [block, fill] : phases[i].data) d[block] = filled(fill);
    return d;
}

void write(Image& image, const Disk& d) {
    for (unsigned b = 0; b < kImageBlocks; ++b) image.put(b, d[b]);
}

Disk read(const Image& image) {
    Disk d;
    for (unsigned b = 0; b < kImageBlocks; ++b) d[b] = image.get(b);
    return d;
}

std::string name(const char* what, size_t head, unsigned n) {
    return std::string(what) + " head " + std::to_string(head) + " n=" + std::to_string(n);
}

// Recovery on `disk`. Generation A: blocks 0..2 are the original ones and the
// rc is 0. A refusal must be 22 and leave every block unchanged. A plan gives
// the same verdict and never writes.
void expectRecovery(const Disk& disk, bool generationA, const std::string& what) {
    Image image;
    write(image, disk);
    RestorePlan plan;
    const Status planned = cp_planRestore(image.path(), &plan);
    if (read(image) != disk) throw std::runtime_error(what + ": plan wrote");
    if (planned.rc != (generationA ? 0 : 22)) {
        throw std::runtime_error(what + ": plan rc " + std::to_string(planned.rc));
    }
    const auto journalBefore = image.journalBytes();
    const Status status = image.restoreJ();
    if (generationA) {
        if (!status.isOk()) throw std::runtime_error(what + ": restore rc " + std::to_string(status.rc));
        const Disk after = read(image);
        const Disk original_ = original();
        for (unsigned b = 0; b < 3; ++b) {
            if (after[b] != original_[b]) throw std::runtime_error(what + ": block " + std::to_string(b) + " is not generation A");
        }
    } else {
        if (status.rc != 22) throw std::runtime_error(what + ": refusal rc " + std::to_string(status.rc));
        if (read(image) != disk || image.journalBytes() != journalBefore)
            throw std::runtime_error(what + ": refusal wrote");
    }
}

unsigned runs = 0;

void run() {
    const std::vector<Phase> phases = trial();
    for (size_t i = 0; i < phases.size(); ++i) {
        if (!phases[i].head) continue;
        const Disk pre = before(phases, i);
        const Block h = headBlock(phases[i]);
        const unsigned mirror = phases[i].mirror;
        // The write completes.
        Disk full = pre;
        full[mirror] = h;
        full[0] = h;
        expectRecovery(full, true, name("complete", i, 0)); ++runs;
        // Activation has already written and flushed the locator (sector 0)
        // before the full block-0 write. This also exercises exactly that cut.
        const auto primary = i == 0 ? torn(h, pre[0], 1) : pre[0];
        for (unsigned mask = 0; mask < 256; ++mask) {
            Disk d = pre;
            d[mirror] = h;
            d[0] = torn(h, primary, mask);
            expectRecovery(d, true, name("torn block 0", i, mask)); ++runs;
        }
        // The mirror may tear only while the prior primary is still intact.
        for (unsigned mask = 0; mask < 256; ++mask) {
            Disk d = pre;
            d[mirror] = torn(h, pre[mirror], mask);
            expectRecovery(d, i != 0, name("torn mirror", i, mask)); ++runs;
        }
        // An invalid primary plus an invalid mirror must refuse, before any write.
        {
            Disk d = pre;
            d[mirror] = torn(h, pre[mirror], 7);
            d[0] = torn(h, pre[0], 3);
            expectRecovery(d, false, name("torn mirror and block 0", i, 0)); ++runs;
        }
        // A readable, matching mirror does not make corrupt backup data valid.
        {
            Disk d = pre;
            d[mirror] = h;
            d[0] = torn(h, pre[0], 1);
            d[7][0] ^= 1;
            expectRecovery(d, false, name("bad data after mirror selection", i, 0)); ++runs;
        }
        // A matching head must still not be written before a missing journal
        // is diagnosed. It is safe to retry with a usable journal.
        {
            Disk d = pre;
            d[mirror] = h;
            d[0] = torn(h, pre[0], 1);
            Image image;
            write(image, d);
            require(cp_restoreCheckpointJ(image.path(), 0, "/no-such-r03-journal").rc == 26,
                    "missing journal refused");
            require(read(image) == d, "missing journal must not write mirror to block 0");
            ++runs;
        }
    }
}

void interrupted() {
    const std::vector<Phase> phases = trial();
    size_t last = 0;
    for (size_t i = 0; i < phases.size(); ++i)
        if (phases[i].head) last = i;
    const Disk pre = before(phases, last);
    const Block h = headBlock(phases[last]);
    Disk d = pre;
    d[phases[last].mirror] = h;
    d[0] = torn(h, pre[0], 3);
    Image image;
    write(image, d);
    const Status cut = image.restoreJ(1);
    require(cut.rc == EAGAIN, "interrupted restore stops at the test limit");
    const Status resumed = image.restoreJ();
    require(resumed.isOk(), "resumed restore after the mirror repair");
    const Disk after = read(image);
    const Disk original_ = original();
    for (unsigned b = 0; b < 3; ++b) require(after[b] == original_[b], "resumed restore is generation A");
    ++runs;
}
}  // namespace d13

int main() {
    using namespace d13;
    try {
        run();
        interrupted();
        std::cout << "PASS d13_torn_head_mirror (" << runs << " cases)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cout << "FAIL d13_torn_head_mirror after " << runs << " cases: " << e.what() << '\n';
        return 1;
    }
}
