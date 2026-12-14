// SPDX-License-Identifier: Apache-2.0
// F01: replay with cursors only on real overlaps. Host-only; every image is an
// anonymous temporary file. Link with --wrap=write,--wrap=fsync.
//
// Random log chains are generated from a model of the driver, and an
// in-memory oracle computes the expected image. Recovery is then cut or failed
// at every write and flush. On a cut, the image keeps the last flushed state
// plus any subset of the writes since then (each kept, lost, or only its
// first block), so unflushed writes may persist in any order. A clean retry,
// and a retry that is itself cut once, must reach the oracle image exactly.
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
}  // namespace base

struct Interruption {};
struct InjectedFailure {};
[[noreturn]] void ioFailure() { throw InjectedFailure{}; }

#ifndef RESTORE_SOURCE
#define RESTORE_SOURCE "../src/restore.inc"
#endif
#include RESTORE_SOURCE

extern "C" ssize_t __real_write(int fd, const void* data, size_t count);
extern "C" int __real_fsync(int fd);

namespace f01 {
constexpr unsigned kBlock = 4096;
constexpr unsigned kSectorsPerBlock = kBlock / kSectorSize;
using Block = std::array<char, kBlock>;
using Disk = std::vector<Block>;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

class Image {
    char path_[32] = "/tmp/f01-replay-XXXXXX";
    base::unique_fd fd_;
    unsigned blocks_;

  public:
    explicit Image(unsigned blocks) : fd_(mkstemp(path_)), blocks_(blocks) {
        require(fd_ >= 0, "mkstemp");
        require(unlink(path_) == 0, "unlink");
        require(ftruncate(fd_, off_t(blocks) * kBlock) == 0, "ftruncate");
    }
    int fd() const { return fd_; }
    std::string path() const { return "/proc/self/fd/" + std::to_string(int(fd_)); }
    Status restore() const { return cp_restoreCheckpoint(path(), 0); }
    Disk read() const {
        Disk disk(blocks_);
        for (unsigned b = 0; b < blocks_; ++b)
            require(pread(fd_, disk[b].data(), kBlock, off_t(b) * kBlock) == kBlock, "pread");
        return disk;
    }
    void write(const Disk& disk) {
        for (unsigned b = 0; b < blocks_; ++b)
            require(pwrite(fd_, disk[b].data(), kBlock, off_t(b) * kBlock) == kBlock, "pwrite");
    }
};

// ---- Recording model ------------------------------------------------------

enum class Op { Write, Flush };
enum class Fault { None, CutBefore, CutAfter, Fail };

struct Pending {
    off64_t offset;
    std::vector<char> data;
};

struct Model {
    Disk stable;
    std::vector<Pending> pending;
    std::vector<Op> events;
    Fault fault = Fault::None;
    size_t target = 0;
    bool injected = false;
    size_t eventsAtInjection = 0;
    size_t headWrites = 0;
    size_t flushes = 0;

    explicit Model(const Image& image) : stable(image.read()) {}
    void inject() {
        injected = true;
        eventsAtInjection = events.size();
    }
};

Model* active = nullptr;
const Image* activeImage = nullptr;
}  // namespace f01

extern "C" ssize_t __wrap_write(int fd, const void* data, size_t count) {
    using namespace f01;
    if (!active) return __real_write(fd, data, count);
    auto& m = *active;
    m.events.push_back(Op::Write);
    const bool target = m.events.size() == m.target;
    if (target && m.fault == Fault::CutBefore) { m.inject(); throw Interruption{}; }
    if (target && m.fault == Fault::Fail) { m.inject(); errno = EIO; return -1; }
    const off64_t offset = lseek64(fd, 0, SEEK_CUR);
    if (offset == 0) ++m.headWrites;
    m.pending.push_back({offset, std::vector<char>((const char*)data, (const char*)data + count)});
    const ssize_t result = __real_write(fd, data, count);
    if (target && m.fault == Fault::CutAfter) { m.inject(); throw Interruption{}; }
    return result;
}

extern "C" int __wrap_fsync(int fd) {
    using namespace f01;
    if (!active) return __real_fsync(fd);
    auto& m = *active;
    m.events.push_back(Op::Flush);
    const bool target = m.events.size() == m.target;
    if (target && m.fault == Fault::CutBefore) { m.inject(); throw Interruption{}; }
    if (target && m.fault == Fault::Fail) { m.inject(); errno = EIO; return -1; }
    ++m.flushes;
    m.stable = activeImage->read();
    m.pending.clear();
    if (target && m.fault == Fault::CutAfter) { m.inject(); throw Interruption{}; }
    return 0;
}

namespace f01 {
struct UseModel {
    UseModel(Model& m, const Image& image) { active = &m; activeImage = &image; }
    ~UseModel() { active = nullptr; activeImage = nullptr; }
};

// Returns true if the run was cut.
bool run(const Image& image, Model& m, Status* status) {
    UseModel use(m, image);
    try {
        *status = image.restore();
        return false;
    } catch (const Interruption&) {
        return true;
    } catch (const InjectedFailure&) {
        *status = {EIO};
        return false;
    }
}

// Choice per pending write: 0 lost, 1 kept, 2 first block only.
Disk survivor(const Model& m, const std::vector<int>& choice) {
    Disk disk = m.stable;
    for (size_t i = 0; i < m.pending.size(); ++i) {
        if (choice[i] == 0) continue;
        const auto& p = m.pending[i];
        size_t bytes = choice[i] == 2 ? std::min<size_t>(kBlock, p.data.size()) : p.data.size();
        for (size_t off = 0; off < bytes; off += kBlock) {
            const size_t block = (p.offset + off) / kBlock;
            memcpy(disk.at(block).data(), p.data.data() + off, kBlock);
        }
    }
    return disk;
}

std::vector<std::vector<int>> choices(const Model& m, std::mt19937& rng) {
    const size_t n = m.pending.size();
    std::vector<int> options(n);
    for (size_t i = 0; i < n; ++i) options[i] = m.pending[i].data.size() > kBlock ? 3 : 2;
    std::vector<std::vector<int>> out;
    double total = 1;
    for (int o : options) total *= o;
    if (total <= 256) {
        std::vector<int> c(n, 0);
        for (;;) {
            out.push_back(c);
            size_t i = 0;
            while (i < n && ++c[i] == options[i]) c[i++] = 0;
            if (i == n) break;
        }
        return out;
    }
    out.push_back(std::vector<int>(n, 0));
    out.push_back(std::vector<int>(n, 1));
    for (size_t i = 0; i < n; ++i) {
        std::vector<int> only(n, 0), but(n, 1);
        only[i] = 1;
        but[i] = 0;
        out.push_back(only);
        out.push_back(but);
    }
    for (int s = 0; s < 64; ++s) {
        std::vector<int> c(n);
        for (size_t i = 0; i < n; ++i) c[i] = int(rng() % options[i]);
        out.push_back(c);
    }
    return out;
}

// ---- Log generation and oracle ------------------------------------------

struct Extent {
    unsigned source, dest, blocks;
};

struct Fixture {
    unsigned blocks;
    Disk start;
    Disk expected;
    size_t entries = 0;
};

Block randomBlock(std::mt19937& rng) {
    Block b;
    for (auto& c : b) c = char(rng());
    return b;
}

log_entry makeEntry(unsigned source, unsigned dest, unsigned blocks, uint32_t crc) {
    return {sector_t(source) * kSectorsPerBlock, sector_t(dest) * kSectorsPerBlock,
            blocks * kBlock, crc};
}

Block page(uint32_t sequence, const std::vector<log_entry>& entries) {
    Block data{};
    const log_sector_v3 header{static_cast<uint32_t>(kMagic), kLogVersion, sizeof(log_sector_v3),
                                 kBlock, static_cast<uint32_t>(entries.size()), sequence,
                                 kSectorsPerBlock, 0, 0};  // head_seq, mirror: not a driver head
    require(entries.size() <= kLogEntries, "page too large");
    memcpy(data.data(), &header, sizeof(header));
    memcpy(data.data() + sizeof(header), entries.data(), entries.size() * sizeof(log_entry));
    // Format 2.0 seal (B09): kHeadTag at kBlock-8, then CRC of the rest of the page.
    memcpy(data.data() + kPartialTagOffset, &kHeadTag, sizeof(kHeadTag));
    uint32_t seal = UINT32_MAX;
    crc32(data.data(), kPartialCRCOffset, &seal);
    memcpy(data.data() + kPartialCRCOffset, &seal, sizeof(seal));
    return data;
}

// pages[k] holds the non-link entries of page sequence k, oldest first.
// Older page k is stored at block 1 + k; the original block zero at block P.
Fixture build(unsigned blocks, const std::vector<std::vector<Extent>>& pages, std::mt19937& rng) {
    const unsigned count = pages.size();
    Fixture f{blocks, Disk(blocks), {}};
    for (auto& b : f.start) b = randomBlock(rng);
    const Block original = f.start[count];
    // Oracle replay of data entries, newest page first, newest entry first.
    Disk img = f.start;
    std::vector<std::vector<uint32_t>> crcs(count);
    for (unsigned k = count; k-- != 0;) {
        crcs[k].resize(pages[k].size());
        for (size_t i = pages[k].size(); i-- != 0;) {
            const auto& e = pages[k][i];
            uint32_t crc = e.source;
            for (unsigned b = 0; b < e.blocks; ++b) crc32(img[e.dest + b].data(), kBlock, &crc);
            crcs[k][i] = crc;
            for (unsigned b = 0; b < e.blocks; ++b) img[e.source + b] = img[e.dest + b];
            ++f.entries;
        }
    }
    img[0] = original;
    f.expected = img;
    Block previous = original;
    unsigned previousAt = count;
    for (unsigned k = 0; k < count; ++k) {
        uint32_t crc = 0;
        crc32(previous.data(), kBlock, &crc);
        std::vector<log_entry> entries{makeEntry(0, previousAt, 1, crc)};
        for (size_t i = 0; i < pages[k].size(); ++i) {
            const auto& e = pages[k][i];
            entries.push_back(makeEntry(e.source, e.dest, e.blocks, crcs[k][i]));
        }
        previous = page(k, entries);
        previousAt = 1 + k;
        if (k + 1 < count) {
            f.start[previousAt] = previous;
            f.expected[previousAt] = previous;
        }
        f.entries++;
    }
    f.start[0] = previous;
    return f;
}

// Random data entries in [first, blocks): own extents disjoint, sizes 1..2.
std::vector<std::vector<Extent>> randomPages(std::mt19937& rng, unsigned pagesCount,
                                             unsigned first, unsigned blocks, unsigned maxEntries) {
    std::vector<std::vector<Extent>> pages(pagesCount);
    for (auto& p : pages) {
        const unsigned n = 1 + rng() % maxEntries;
        while (p.size() < n) {
            const unsigned size = rng() % 4 == 0 ? 2 : 1;
            const unsigned span = blocks - first - size + 1;
            const unsigned source = first + rng() % span, dest = first + rng() % span;
            if (source < dest + size && dest < source + size) continue;
            p.push_back({source, dest, size});
        }
    }
    return pages;
}

void verifyRetry(Image& image, const Fixture& f, std::mt19937& rng, bool cutAgain,
                 size_t* scenarios) {
    const Disk before = image.read();
    if (cutAgain && before != f.expected) {
        // Cut the retry once at a random event, keeping a random subset.
        Model probe(image);
        Status status;
        require(!run(image, probe, &status) && status.isOk(), "probe retry");
        image.write(before);
        if (!probe.events.empty()) {
            Model m(image);
            m.fault = rng() % 2 ? Fault::CutBefore : Fault::CutAfter;
            m.target = 1 + rng() % probe.events.size();
            require(run(image, m, &status), "second cut");
            auto c = choices(m, rng);
            image.write(survivor(m, c[rng() % c.size()]));
            ++*scenarios;
        }
    }
    const Disk retryStart = image.read();
    Status status = image.restore();
    if (retryStart == f.expected) {
        require(!status.isOk(), "completed image has no replay log");
    } else {
        require(status.isOk(), "retry after cut or failure");
    }
    require(image.read() == f.expected, "replay must match the oracle image");
    require(!image.restore().isOk() && image.read() == f.expected, "second recovery after completion");
}

// Every cut and failure point of one fixture. Returns scenarios checked.
size_t exhaust(const Fixture& f, std::mt19937& rng) {
    Image image(f.blocks);
    image.write(f.start);
    Model clean(image);
    Status status;
    require(!run(image, clean, &status) && status.isOk(), "restore without faults");
    require(image.read() == f.expected && clean.stable == f.expected, "clean replay matches oracle");
    size_t scenarios = 1;
    for (size_t t = 1; t <= clean.events.size(); ++t) {
        for (Fault fault : {Fault::CutBefore, Fault::CutAfter, Fault::Fail}) {
            image.write(f.start);
            Model m(image);
            m.fault = fault;
            m.target = t;
            const bool cut = run(image, m, &status);
            require(m.injected, "fault not reached");
            if (fault == Fault::Fail) {
                require(!cut && !status.isOk() && m.events.size() == m.eventsAtInjection,
                        "I/O failure must stop recovery");
                image.write(survivor(m, std::vector<int>(m.pending.size(), 1)));
                verifyRetry(image, f, rng, false, &scenarios);
                ++scenarios;
                continue;
            }
            require(cut, "expected a cut");
            for (const auto& c : choices(m, rng)) {
                image.write(survivor(m, c));
                verifyRetry(image, f, rng, rng() % 8 == 0, &scenarios);
                ++scenarios;
            }
        }
    }
    return scenarios;
}

size_t randomChains(unsigned seeds, unsigned blocks, unsigned maxPages, unsigned maxEntries) {
    size_t scenarios = 0;
    for (unsigned seed = 1; seed <= seeds; ++seed) {
        std::mt19937 rng(seed * 7919 + blocks);
        const unsigned pagesCount = 1 + rng() % maxPages;
        const auto pages = randomPages(rng, pagesCount, pagesCount + 1, blocks, maxEntries);
        const auto f = build(blocks, pages, rng);
        try {
            scenarios += exhaust(f, rng);
        } catch (const std::exception& e) {
            throw std::runtime_error("seed " + std::to_string(seed) + ": " + e.what());
        }
    }
    return scenarios;
}

// One page of many disjoint entries, then one entry whose target is a backup
// read earlier in the same page. Check the barrier count and the cursor.
size_t barriers() {
    constexpr unsigned kData = 160;
    const unsigned blocks = 2 + 2 * kData + 4;
    std::vector<Extent> entries;
    // Oldest first: entry 1 restores block 2 from 2 + kData. Replay runs it
    // last, after the newest entry wrote into that backup.
    for (unsigned i = 0; i < kData; ++i) entries.push_back({2 + i, 2 + kData + i, 1});
    entries.push_back({2 + kData, blocks - 1, 1});
    std::mt19937 rng(1);
    const auto f = build(blocks, {entries}, rng);
    Image image(blocks);
    image.write(f.start);
    Model m(image);
    Status status;
    require(!run(image, m, &status) && status.isOk(), "restore");
    require(image.read() == f.expected, "matches oracle");
    // Newest entry writes block 2 + kData, which no earlier-replayed entry
    // read: only the initial cursor. The other 160 are disjoint from all
    // backups read before them. So: start cursor (2 flushes, 1 head), link
    // (2 flushes, 1 head).
    std::cout << "  " << f.entries << " entries: " << m.flushes << " flushes, " << m.headWrites
              << " head writes\n";
    require(m.flushes <= 4 && m.headWrites <= 2, "disjoint entries must not force cursors");

    // Now make the oldest data entry restore into the backup of a newer one.
    entries.front() = {2 + kData + 5, 2, 1};
    std::mt19937 rng2(2);
    const auto g = build(blocks, {entries}, rng2);
    Image second(blocks);
    second.write(g.start);
    Model n(second);
    require(!run(second, n, &status) && status.isOk(), "restore with overlap");
    require(second.read() == g.expected, "overlap matches oracle");
    std::cout << "  overlap: " << n.flushes << " flushes, " << n.headWrites << " head writes\n";
    require(n.headWrites == 3, "an overlap must force exactly one more cursor");
    return 2;
}
}  // namespace f01

int main(int argc, char** argv) {
    const unsigned seeds = argc > 1 ? std::stoul(argv[1]) : 60;
    size_t passed = 0, groups = 0;
    const auto group = [&](const char* name, auto test) {
        ++groups;
        try {
            const size_t n = test();
            std::cout << "PASS " << name << " (" << n << " scenarios)\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << name << ": " << e.what() << '\n';
        }
    };
    group("barrier count", [] { return f01::barriers(); });
    group("dense overlaps, up to 3 pages", [&] { return f01::randomChains(seeds, 12, 3, 6); });
    group("sparse, up to 3 pages", [&] { return f01::randomChains(seeds, 40, 3, 8); });
    group("long pages", [&] { return f01::randomChains(seeds / 4 + 1, 24, 2, 24); });
    std::cout << "F01 replay: " << passed << "/" << groups << " groups passed\n";
    return passed == groups ? 0 : 1;
}
