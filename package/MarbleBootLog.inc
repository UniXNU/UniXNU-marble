// The first 384 KiB of the existing 1 MiB userdata tail reserve. Each boot
// owns two alternating snapshots and a dedicated panic record. Never touch
// the previous boot's bank until a complete newer record can be read back.
namespace {
struct BootRecord {
    char magic[8];
    uint64_t boot, sequence, ticks;
    uint32_t size, checksum;
    char text[65536 - 40];
};
static_assert(sizeof(BootRecord) == 65536);
constexpr unsigned recordBlocks = sizeof(BootRecord) / 4096;
constexpr unsigned bankRecords = 3, logBlocks = 2 * bankRecords * recordBlocks;
static BootRecord *records;
static uint64_t logBase, bootNumber;
static unsigned panicStarted;
extern "C" {
BootRecord *marble_previous_log;
extern char native_root_block_panic_text[4096], native_resident_panic_message[512];
}

static uint32_t logChecksum(const BootRecord &r) {
    uint32_t hash = 2166136261U;
    auto bytes = reinterpret_cast<const unsigned char *>(&r);
    for (unsigned i = 0; i < 36; ++i) hash = (hash ^ bytes[i]) * 16777619U;
    for (unsigned i = 0; i < r.size; ++i) hash = (hash ^ uint8_t(r.text[i])) * 16777619U;
    return hash;
}

static void fillRecord(BootRecord &r, uint64_t seq, const char *panicText) {
    memcpy(r.magic, "MRBLOG01", 8);
    r.boot = bootNumber;
    r.sequence = seq;
    r.ticks = mach_absolute_time();
    r.size = 0;
    if (msgbufp && msgbufp->msg_size > 0 && msgbufp->msg_bufc) {
        unsigned size = unsigned(msgbufp->msg_size), end = unsigned(msgbufp->msg_bufx);
        unsigned count = MIN(size, unsigned(sizeof(r.text) - (panicText ? 4120 : 0)));
        unsigned start = (end + size - count) % size;
        unsigned first = MIN(count, size - start);
        memcpy(r.text, msgbufp->msg_bufc + start, first);
        memcpy(r.text + first, msgbufp->msg_bufc, count - first);
        r.size = count;
    }
    if (panicText) r.size += unsigned(snprintf(r.text + r.size, 4120, "\nPANIC\n%.4095s\n", panicText));
    r.checksum = logChecksum(r);
}

static void logWorker(void *, wait_result_t) {
    BootRecord &snapshot = records[0];
    uint64_t seq = 0;
    int last = -1;
    while (!__atomic_load_n(&panicStarted, __ATOMIC_ACQUIRE)) {
        int cursor = msgbufp ? msgbufp->msg_bufx : -1;
        if (cursor != last) {
            fillRecord(snapshot, seq + 1, nullptr);
            if (hostWrite4k(0, logBase + (seq & 1) * recordBlocks, recordBlocks, &snapshot, true) == kIOReturnSuccess) {
                last = cursor;
                ++seq;
            } else break;
        }
        IOSleep(1000);
    }
    thread_terminate(current_thread());
}

static void startLog(uint64_t first) {
    records = static_cast<BootRecord *>(IOMallocZero(3 * sizeof(BootRecord)));
    if (!records) return;
    BootRecord &snapshot = records[0];
    marble_previous_log = &records[1];
    for (unsigned i = 0; i < 2 * bankRecords; ++i) {
        if (hostRead4k(0, first + i * recordBlocks, recordBlocks, &snapshot) != kIOReturnSuccess) return;
        if (memcmp(snapshot.magic, "MRBLOG01", 8) || snapshot.size > sizeof(snapshot.text) ||
            snapshot.checksum != logChecksum(snapshot)) continue;
        if (snapshot.boot > marble_previous_log->boot ||
            (snapshot.boot == marble_previous_log->boot && snapshot.sequence > marble_previous_log->sequence))
            memcpy(marble_previous_log, &snapshot, sizeof(snapshot));
    }
    bootNumber = marble_previous_log->boot + 1;
    logBase = first + (bootNumber & 1) * bankRecords * recordBlocks;
    printf("MarbleBootLog: boot=%llu previous=%llu bytes=%u\n", bootNumber, marble_previous_log->boot, marble_previous_log->size);
    thread_t thread;
    if (kernel_thread_start(logWorker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
}

extern "C" void marble_panic_save(void) {
    if (!logBase || !gHost.ready || gSlotCount < 2 || __atomic_exchange_n(&panicStarted, 1, __ATOMIC_ACQ_REL)) return;
    const uint64_t lba = logBase + 2 * recordBlocks;
    if (!hostInWindow(lba, recordBlocks)) return;
    BootRecord &emergency = records[2];
    fillRecord(emergency, ~0ULL, native_root_block_panic_text[0] ? native_root_block_panic_text : native_resident_panic_message);
    // The pool excludes its final slot. Do not acquire locks or switch other CPUs into panic mode.
    const UfsSlot slot = ufsSlot(gSlotCount - 1);
    static_assert(sizeof(emergency) <= kDataMax);
    memcpy(slot.data, &emergency, sizeof(emergency));
    uint8_t cdb[10] = {0x2a, 8, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8),
                       uint8_t(lba), 0, 0, recordBlocks, 0};
    uint32_t scsi;
    (void)hostScsiDir(slot, 0, cdb, 10, 1, sizeof(emergency), 500000, &scsi);
}
