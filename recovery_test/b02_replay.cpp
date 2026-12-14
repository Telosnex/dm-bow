// SPDX-License-Identifier: Apache-2.0
// Reuse the file-backed image, restore adapter, and log fixture from B01.
#define main b01_test_main
#include "recovery_test.cpp"
#undef main

extern "C" off64_t __real_lseek64(int fd, off64_t offset, int whence);
extern "C" ssize_t __real_write(int fd, const void* data, size_t count);
extern "C" int __real_fsync(int fd);

namespace b02 {
using namespace recovery_test;
using Disk = std::array<Block, kImageBlocks>;

enum class Op { Write, Flush };
enum class Fault { None, CutBefore, CutAfter, FailBefore, FailAfter, ShortWrite, BadSeek, FailedSeek };
enum class Cache { Lose, Keep, LastWrite, FirstBlock };

struct Event {
    Op op;
    off64_t offset = 0;
    size_t size = 0;
};

Disk readDisk(int fd) {
    Disk disk;
    require(pread(fd, &disk, sizeof(disk), 0) == sizeof(disk), "snapshot image");
    return disk;
}

void writeDisk(const Image& image, const Disk& disk) {
    require(pwrite(image.fd(), &disk, sizeof(disk), 0) == sizeof(disk), "reset image");
}

// The file holds the current (volatile) view. 'stable' holds exactly the state
// captured by the last successful barrier. Before fsync, a cut may retain
// all writes, only the last write (to model reordering), or only its first
// block for a multi-block data write.
struct Model {
    Disk stable;
    Fault fault;
    size_t target;
    bool injected = false;
    size_t eventsAtInjection = 0;
    std::vector<Event> events;
    std::optional<Event> pending;

    Model(const Image& image, Fault fault = Fault::None, size_t target = 0)
        : stable(readDisk(image.fd())), fault(fault), target(target) {}

    void inject() {
        injected = true;
        eventsAtInjection = events.size();
    }

    void persist(int fd) {
        stable = readDisk(fd);
        pending.reset();
    }

    void cutTo(const Image& image, Cache cache) {
        if (pending && cache == Cache::Keep) {
            persist(image.fd());
        } else if (pending && (cache == Cache::LastWrite || cache == Cache::FirstBlock)) {
            const auto block = pending->offset / kBlock;
            const auto count = cache == Cache::LastWrite ? pending->size / kBlock : 1;
            if (cache == Cache::LastWrite || block != 0) {
                for (size_t n = 0; n < count; ++n) stable.at(block + n) = image.get(block + n);
            }
        }
        writeDisk(image, stable);
    }
};

Model* active = nullptr;
struct UseModel {
    explicit UseModel(Model& model) { active = &model; }
    ~UseModel() { active = nullptr; }
};

Status restore(const Image& image, Model& model) {
    UseModel use(model);
    try {
        return image.restore();
    } catch (const std::system_error&) {
        // The pre-fix adapter reports write/flush failures by throwing instead
        // of returning Status. Treat it as a failure, but not a simulated cut.
        return {EIO};
    }
}
}  // namespace b02

extern "C" off64_t __wrap_lseek64(int fd, off64_t offset, int whence) {
    using namespace b02;
    // In the disjoint fixture block 4 is only sought to restore data, not to
    // read any backup. A positive-but-wrong seek must fail before writing.
    if (active && !active->injected && offset == 4 * kBlock && whence == SEEK_SET) {
        if (active->fault == Fault::BadSeek) {
            active->inject();
            return __real_lseek64(fd, offset + kBlock, whence);
        }
        if (active->fault == Fault::FailedSeek) {
            active->inject();
            errno = EIO;
            return -1;
        }
    }
    return __real_lseek64(fd, offset, whence);
}

extern "C" ssize_t __wrap_write(int fd, const void* data, size_t count) {
    using namespace b02;
    if (!active) return __real_write(fd, data, count);
    auto& model = *active;
    const Event event{Op::Write, __real_lseek64(fd, 0, SEEK_CUR), count};
    model.events.push_back(event);
    const bool target = model.events.size() == model.target;
    if (target && model.fault == Fault::CutBefore) {
        model.inject();
        throw Interruption{};
    }
    if (target && model.fault == Fault::FailBefore) {
        model.inject();
        errno = EIO;
        return -1;
    }
    if (target && model.fault == Fault::ShortWrite) {
        model.inject();
        require(event.offset > 0 && count > kBlock, "short write target must be multi-block data");
        count = kBlock;
    }
    model.pending = Event{Op::Write, event.offset, count};
    const auto result = __real_write(fd, data, count);
    if (target && model.fault == Fault::CutAfter) {
        model.inject();
        throw Interruption{};
    }
    return result;
}

extern "C" int __wrap_fsync(int fd) {
    using namespace b02;
    if (!active) return __real_fsync(fd);
    auto& model = *active;
    model.events.push_back(Event{Op::Flush});
    const bool target = model.events.size() == model.target;
    if (target && model.fault == Fault::CutBefore) {
        model.inject();
        throw Interruption{};
    }
    if (target && model.fault == Fault::FailBefore) {
        model.inject();
        errno = EIO;
        return -1;
    }
    model.persist(fd);
    if (target && model.fault == Fault::CutAfter) {
        model.inject();
        throw Interruption{};
    }
    if (target && model.fault == Fault::FailAfter) {
        model.inject();
        errno = EIO;
        return -1;
    }
    return 0;
}

namespace b02 {
struct Fixture {
    Image image;
    Disk start;
    Disk expected;

    explicit Fixture(bool overlap) {
        for (unsigned block = 0; block < kImageBlocks; ++block)
            image.put(block, filled('a' + block));
        const auto zero = image.get(12);
        const auto olderData = filled('O');
        const auto older = logBlock(0, {entry(0, 12, zero), entry(2, 8, olderData)});
        const auto newerData = image.get(9);
        const auto overlappingData = image.get(10);
        const auto secondBlock = image.get(11);
        log_entry multi = entry(4, 10, overlappingData);
        multi.size = 2 * kBlock;
        uint32_t checksum = multi.checksum;
        crc32(secondBlock.data(), kBlock, &checksum);
        multi.checksum = checksum;
        image.put(13, older);
        if (overlap) {
            // 8 has itself been changed since it first backed up 2. In the
            // newest page restores 9->8 and then 10->9. A stale cursor
            // covering 9->8 would re-read 9 after it had been restored from 10.
            image.put(9, olderData);
            image.put(0, logBlock(1, {entry(0, 13, older), entry(9, 10, overlappingData),
                                    entry(8, 9, olderData)}));
        } else {
            image.put(8, olderData);
            image.put(0, logBlock(1, {entry(0, 13, older), entry(6, 9, newerData), multi}));
        }
        start = readDisk(image.fd());
        expected = start;
        expected[0] = zero;
        expected[2] = olderData;
        if (overlap) {
            expected[8] = olderData;
            expected[9] = overlappingData;
        } else {
            expected[4] = overlappingData;
            expected[5] = secondBlock;
            expected[6] = newerData;
        }
    }

    void resume() {
        Model retry(image);
        const auto before = readDisk(image.fd());
        const Status result = restore(image, retry);
        if (before == expected) {
            require(!result.isOk() && retry.events.empty(), "completed image has no replay log");
        } else {
            require(result.isOk(), "retry after modeled power cut or I/O failure");
        }
        require(retry.stable == expected, "durable replay must match the whole reference image");
        require(readDisk(image.fd()) == expected, "replay must match the whole reference image");
        require(!image.restore().isOk(), "second recovery after completion sees no log");
        require(readDisk(image.fd()) == expected, "second recovery changed a completed image");
    }
};

size_t cases(Fixture& fixture) {
    auto& image = fixture.image;
    Model clean(image);
    require(restore(image, clean).isOk(), "restore without faults");
    require(clean.stable == fixture.expected, "no-fault recovery durable image");
    size_t count = 1;
    for (size_t i = 1; i <= clean.events.size(); ++i) {
        const auto event = clean.events.at(i - 1);
        for (const auto fault : {Fault::CutBefore, Fault::CutAfter, Fault::FailBefore,
                                 Fault::FailAfter, Fault::ShortWrite}) {
            if (fault == Fault::FailAfter && event.op != Op::Flush) continue;
            if (fault == Fault::ShortWrite && (event.op != Op::Write || event.offset == 0 ||
                                               event.size <= kBlock)) continue;
            for (const auto cache : {Cache::Lose, Cache::Keep, Cache::LastWrite, Cache::FirstBlock}) {
                writeDisk(image, fixture.start);
                Model replay(image, fault, i);
                if (fault == Fault::CutBefore || fault == Fault::CutAfter) {
                    bool interrupted = false;
                    try { restore(image, replay); }
                    catch (const Interruption&) { interrupted = true; }
                    require(interrupted, "expected a power cut");
                } else {
                    require(!restore(image, replay).isOk(), "must report an I/O fault");
                    require(replay.events.size() == replay.eventsAtInjection,
                            "mutation or flush after an I/O fault");
                }
                require(replay.injected, "fault did not trigger");
                replay.cutTo(image, cache);
                fixture.resume();
                ++count;
            }
        }
    }
    return count;
}

void seekFault(Fault fault) {
    Fixture fixture(false);
    Model model(fixture.image, fault);
    const auto result = restore(fixture.image, model);
    require(model.injected, "seek fault not reached");
    require(!result.isOk() && model.events.size() == model.eventsAtInjection,
            "must reject failed or wrong write seek before writing data");
    model.cutTo(fixture.image, Cache::Keep);
    fixture.resume();
}
}  // namespace b02

int main() {
    size_t passed = 0;
    const auto run = [&](const char* name, auto test) {
        try {
            const auto scenarios = test();
            std::cout << "PASS " << name << " (" << scenarios << " scenarios)\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << name << ": " << e.what() << '\n';
        }
    };
    run("disjoint, page switch and multi-block data", [] {
        b02::Fixture fixture(false);
        return b02::cases(fixture);
    });
    run("overlapping across records and pages", [] {
        b02::Fixture fixture(true);
        return b02::cases(fixture);
    });
    run("failed write seek", [] { b02::seekFault(b02::Fault::FailedSeek); return 1; });
    run("wrong nonnegative write seek", [] { b02::seekFault(b02::Fault::BadSeek); return 1; });
    std::cout << "B02 replay: " << passed << "/4 groups passed\n";
    return passed == 4 ? 0 : 1;
}
