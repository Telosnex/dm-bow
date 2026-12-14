// SPDX-License-Identifier: Apache-2.0
// D05: a trial that moves the live block 0 twice, across a log rollover,
// restored with a cut at every write, flush and torn sector set.
//
// The log is what the driver writes (KUnit d05_second_relocation):
//   page 0 (sequence 0, live block 0 at block 3):
//     link 0 <- 2 (the original block 0, A), relocation 1 -> 3 (unchecked)
//   page 1 (sequence 1, live block 0 at block 4):
//     link 0 <- 7 (copy of page 0), relocation 3 -> 4 (unchecked),
//     6 -> 5 (C, changed during the trial)
// Blocks 1, 3 and 4 were free when the checkpoint started.
#define R03_NO_MAIN
#include "r03_journal.cpp"

namespace d05 {
using namespace r03;

log_entry moved(unsigned source, unsigned dest) {
    return {sector_t(source) * kSectorsPerBlock, sector_t(dest) * kSectorsPerBlock,
            kBlock | kUncheckedFlag, 0};
}

void setup(Image& image) {
    image.put(2, filled('A'));
    image.put(5, filled('C'));
    const auto page0 = logBlock(0, {entry(0, 2, filled('A')), moved(1, 3)}, kMagic,
                                3 * kSectorsPerBlock);
    image.put(7, page0);
    image.put(1, filled('N'));   // the filesystem's write that moved block 1
    image.put(3, filled('M'));   // the filesystem's write that moved block 3
    image.put(4, filled('L'));   // live block 0 at the end of the trial
    image.put(6, filled('X'));   // C changed during the trial
    image.put(0, logBlock(1, {entry(0, 7, page0), moved(3, 4), entry(6, 5, filled('C'))}, kMagic,
                          4 * kSectorsPerBlock));
}

size_t run() {
    Image image;
    setup(image);
    planIsReadOnly(image, true);
    RestorePlan plan;
    require(cp_planRestore(image.path(), &plan).isOk(), "plan");
    require(plan.sector == 2 * kSectorsPerBlock && plan.digest == digestOf(filled('A')),
            "plan names the original block 0");
    Model clean(image);
    require(restore(clean).isOk(), "clean restore");
    const Disk expected = clean.stable.disk;
    require(expected[0] == filled('A') && expected[6] == filled('C'), "generation A");
    // Replay copies the last live block 0 back along both moves.
    require(expected[3] == filled('L') && expected[1] == filled('L'), "both moves replayed");
    std::optional<Snapshot> tornFinal;
    std::optional<Snapshot> tornCursor;
    size_t cuts = checkEvents(image, clean.events, expected, &tornFinal, &tornCursor);
    require(tornFinal.has_value() && tornCursor.has_value(), "torn final and progress pages");

    // The live block changes after each move, so a CRC recorded at the
    // first move ('K') no longer matches. This is why the driver marks the
    // move unchecked. Recovery refuses such a log without a write.
    Image bad;
    setup(bad);
    const auto page0 = logBlock(0, {entry(0, 2, filled('A')), entry(1, 3, filled('K'))}, kMagic,
                                3 * kSectorsPerBlock);
    bad.put(7, page0);
    bad.put(0, logBlock(1, {entry(0, 7, page0), moved(3, 4), entry(6, 5, filled('C'))}, kMagic,
                        4 * kSectorsPerBlock));
    Model refused(bad);
    {
        UseModel use(refused);
        require(bad.restoreJ().rc == EINVAL, "a moved block whose CRC no longer matches");
    }
    require(refused.events.empty(), "refusal wrote");
    return cuts;
}
}  // namespace d05

int main() {
    try {
        const auto cuts = d05::run();
        std::cout << "PASS d05_replay (" << cuts << " cuts; two relocations, one rollover)\n";
        return 0;
    } catch (const std::exception& err) {
        std::cerr << "FAIL d05_replay: " << err.what() << '\n';
        return 1;
    }
}
