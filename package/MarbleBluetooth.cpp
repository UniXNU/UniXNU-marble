/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include "qbt.h"
#include "qbt_geni.h"
#include "qbt_transport.h"
#include "MarbleBluetoothPlatform.h"
#include "SmmuBypass.h"

#include "MarbleWcnPower.h"
#include "MarbleBluetoothFirmware.h"

extern "C" int armcpu_spi_attach(uint32_t,bool,void(*)(void *),void *,uint32_t *,uint64_t *);
extern "C" int armcpu_spi_share(uint32_t,void(*)(void *),void *);
extern "C" int armcpu_spi_mask(uint32_t,bool);
extern "C" volatile int marble_addon_install_result;
extern "C" {
volatile uint64_t native_bluetooth_stats[32];
/* Connection metadata survives controller power cycles. No addresses, link
 * keys, passkeys, ACL contents or advertising payloads enter these records.
 * Columns: sequence, time ns, direction (0 RX, 1 TX, 2 power), event/opcode,
 * handle, status, public capability flags, parameter length.
 */
volatile uint64_t native_bluetooth_link_events[128][8];
volatile uint32_t native_bluetooth_link_event_count;
/* Per-direction HCI ACL frame and byte counts, without ACL payloads. */
volatile uint64_t native_bluetooth_acl_stats[4];
/* The connection timeline survives bursts of scan reconfiguration. */
volatile uint64_t native_bluetooth_connection_events[64][8];
volatile uint32_t native_bluetooth_connection_event_count;
uint8_t native_bluetooth_boot_rx[512];
volatile uint32_t native_bluetooth_boot_rx_length;
uint8_t native_bluetooth_boot_tail[256];
volatile uint32_t native_bluetooth_boot_tail_length;
/* log-bluetooth=2: pins before TX, RX bytes before TX, then pins, engine status and download reports when startup returns. */
volatile uint32_t native_bluetooth_boot_state[12];
/* log-bluetooth=2: live pid and starts seen for bluetoothd, then for BlueTool. */
volatile uint32_t native_bluetooth_processes[4];
/* log-bluetooth=2: printable runs in controller output, which carry its assert text. */
char *volatile native_bluetooth_boot_text;
volatile uint32_t native_bluetooth_boot_text_length;
/* In-band sleep: wake indications sent, wake acknowledgements sent, sleep indications sent, clock stops undone by a wake
 * inside the stop, writes an idle UART refused, interrupts of the shared line that found the wake disarmed, RX stop timeouts, wakes taken. */
volatile uint64_t native_bluetooth_ibs[8];
/* Per HCI discovery command: sent, completed, status; then received report counts. */
volatile uint32_t native_bluetooth_discovery[18];
uint8_t native_bluetooth_last_2043[64];
volatile uint32_t native_bluetooth_last_2043_len;
volatile uint32_t native_bluetooth_opcode_stats[16][4];
}
namespace {
static const uint16_t kDiagOpcodes[16] = {
    0x0c03, 0x0c6d, 0x2001, 0x2005,
    0x2006, 0x200b, 0x200c, 0x200d,
    0x200f, 0x2010, 0x2011, 0x2014,
    0x2035, 0x2036, 0x2041, 0x2043,
};
static int diagOpcodeIndex(unsigned op) {
    for (unsigned i = 0; i < 16; ++i)
        if (kDiagOpcodes[i] == op) return (int)i;
    return -1;
}
struct Region {IOMemoryMap *map;volatile uint32_t *va;};
struct Bluetooth {
    Region gcc,uart,wrapper,tlmm,smmu;
    IOService *radio;
    IOBufferMemoryDescriptor *dma;
    struct smmu_plan domain;
    uint64_t dma_address;
    struct qbt_geni geni;
    struct qbt *core;
    uint64_t rx_sequence;
    uint64_t rxWakeUntil;
    uint64_t aclHandles[64];
    unsigned aclHandleCount;
    uint32_t pending,rx_wake,power_request,started;
    uint32_t awdl_coex_want,awdl_coex_applied;
    volatile uint32_t sleep_requested,sleep_seq,sleep_acked;
    unsigned log,baud,keepUartClock;
    uint8_t address[6];
    uint32_t lastFault[4];
    uint32_t lastFifoWc;
    uint64_t txStallSinceNs;
    uint64_t txStallDeadlineNs;
    bool resources,powered,gated,clocked,serial_irq,wake_irq,service,initializing,loopback;
    bool sleep_quiesced,sleep_gated_by_us;
    uint8_t loop_rx[16];unsigned loop_length;
} bt;
constexpr unsigned kRx=79,kBtEnable=81,kSwCtrl=82,kXo=204;
constexpr size_t kTlmmBytes=0x100000;
static_assert((kXo+1)*4096u<=kTlmmBytes,"Bluetooth GPIO exceeds the TLMM mapping");
constexpr uint32_t kBtEnableCfg=(7u<<6)|(1u<<9); // bt-en-pins: 16 mA, no bias, output
constexpr uint32_t kDmaBytes=32768;
constexpr uint32_t kOperatingBaud=3000000;
// Qualcomm retries an unacknowledged IBS WAKE_IND every 100 ms.
constexpr uint64_t kRxWakeGraceNs = 250000000ULL;
constexpr uint64_t kStartupGraceNs=5000000000ULL;
constexpr uint64_t kDisconnectGraceNs=500000000ULL;
bool map(Region &r,uint64_t base,size_t bytes) {
    if(r.va)return true;
    IODeviceMemory *memory=IODeviceMemory::withRange(base,bytes);
    r.map=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if(memory)memory->release();r.va=r.map?reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()):nullptr;
    return r.va!=nullptr;
}
void barrier(){__asm__ volatile("dsb sy" ::: "memory");}
uint64_t nowNs(void *){uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns;}
static bool connectionOpcode(unsigned opcode) {
    switch (opcode) {
    case 0x0405: case 0x0406: case 0x0408: case 0x0409: case 0x040a:
    case 0x0411: case 0x0413: case 0x0419: case 0x041b: case 0x041c:
    case 0x041d: case 0x041f: case 0x042b: case 0x0434: case 0x042c:
    case 0x042d: case 0x200d: case 0x200e: case 0x2013: case 0x2016:
    case 0x2019: case 0x201a: case 0x201b: case 0x2043:
        return true;
    default:
        return false;
    }
}
static void putEvent(volatile uint64_t (*ring)[8], unsigned count, volatile uint32_t *counter,
    unsigned direction, unsigned code, unsigned handle, unsigned status, unsigned flags, unsigned length) {
    uint32_t sequence = __atomic_add_fetch(counter, 1u, __ATOMIC_RELAXED);
    volatile uint64_t *row = ring[(sequence - 1) % count];
    row[0] = 0;
    row[1] = nowNs(nullptr);
    row[2] = direction;
    row[3] = code;
    row[4] = handle;
    row[5] = status;
    row[6] = flags;
    row[7] = length;
    __atomic_store_n(&row[0], sequence, __ATOMIC_RELEASE);
}
void linkEvent(unsigned direction, unsigned code, unsigned handle, unsigned status, unsigned flags, unsigned length) {
    putEvent(native_bluetooth_link_events, 128, &native_bluetooth_link_event_count,
        direction, code, handle, status, flags, length);
    if (direction == 2 || (direction == 0 && code <= 0xff) || connectionOpcode(code))
        putEvent(native_bluetooth_connection_events, 64, &native_bluetooth_connection_event_count,
            direction, code, handle, status, flags, length);
}
static bool initializationOpcode(unsigned opcode) {
    return opcode == 0x0401 || opcode == 0x0402 ||
        (opcode >= 0x0c00 && opcode < 0x2100) || (opcode & 0xfc00) == 0xfc00;
}
void resetAclHandles() {
    memset(bt.aclHandles, 0, sizeof(bt.aclHandles));
    bt.aclHandleCount = 0;
}
void updateAclHandle(unsigned handle, bool connected) {
    if (handle > 0xeff) return;
    uint64_t &word = bt.aclHandles[handle / 64];
    const uint64_t bit = UINT64_C(1) << (handle % 64);
    if (connected && !(word & bit)) {
        word |= bit;
        ++bt.aclHandleCount;
    } else if (!connected && (word & bit)) {
        word &= ~bit;
        --bt.aclHandleCount;
    }
}
void traceHci(void *,bool tx,uint8_t type,const uint8_t *p,size_t n) {
    if (bt.initializing) return;
    if (type == 2 && n == 4) {
        unsigned dir = tx ? 2 : 0;
        native_bluetooth_acl_stats[dir] = native_bluetooth_acl_stats[dir] + 1;
        native_bluetooth_acl_stats[dir + 1] = native_bluetooth_acl_stats[dir + 1] + (p[2] | (unsigned)p[3] << 8);
        return;
    }
    if(tx && type==1 && n>=3) {
        unsigned op=p[0]|unsigned(p[1])<<8;
        int d = diagOpcodeIndex(op);
        if (d >= 0) {
            __atomic_add_fetch(&native_bluetooth_opcode_stats[d][0], 1u, __ATOMIC_RELAXED);
            native_bluetooth_opcode_stats[d][3] = (uint32_t)__atomic_load_n(&native_bluetooth_link_event_count, __ATOMIC_RELAXED) + 1u;
        }
        if (!initializationOpcode(op) && !connectionOpcode(op)) return;
        const bool hasHandle = op == 0x0406 || op == 0x0411 || op == 0x0413 ||
            op == 0x1408 || op == 0x2013 || op == 0x2016 || op == 0x2019;
        unsigned handle = hasHandle && n >= 5 ? p[3] | (unsigned(p[4]) << 8) : 0;
        unsigned status=op==0x0434 && n>=10?p[9]:0;
        unsigned flags=op==0x042b && n>=12?p[9]|unsigned(p[10])<<8|unsigned(p[11])<<16:0;
        if (op == 0x0405 && n >= 16) {
            unsigned packet_type = p[9] | (unsigned)p[10] << 8;
            flags = packet_type | ((unsigned)(p[11] & 3) << 16) |
                ((unsigned)(p[14] >> 7) << 18) | ((unsigned)(p[15] & 1) << 19);
        } else if (op == 0x0413 && n == 6) {
            flags = p[5];
        } else if (op == 0x0406 && n == 6) {
            flags = p[5]; // HCI disconnect reason requested by the host
        } else if (op == 0x0c6d && n == 5) {
            flags = p[3] | (unsigned(p[4]) << 8);
        } else if (op == 0x2036 && n == 28) {
            flags = p[3] | (unsigned(p[4]) << 8) | (unsigned(p[5]) << 16) |
                (unsigned(p[13]) << 24);
        } else if (op == 0x2035 && n == 10) {
            flags = p[3];
        } else if (op == 0x2039 && n >= 5) {
            flags = p[3] | (unsigned(p[4]) << 8);
            if (n >= 9) {
                handle = p[5];
                flags |= unsigned(p[6]) << 16 | unsigned(p[7]) << 24;
                status = p[8];
            }
        } else if (op == 0x2041 && n >= 11) {
            flags = p[5] | (unsigned(p[6]) << 8) | (unsigned(p[7]) << 16) |
                (unsigned(p[9]) << 24);
        } else if (op == 0x2043 && n >= 29) {
            uint32_t copy = n < sizeof(native_bluetooth_last_2043) ? (uint32_t)n : (uint32_t)sizeof(native_bluetooth_last_2043);
            memcpy(native_bluetooth_last_2043, p, copy);
            __atomic_store_n(&native_bluetooth_last_2043_len, copy, __ATOMIC_RELEASE);
            // Initiator policy, own address type and PHY mask. Omit peer address.
            flags = p[3] | (unsigned(p[4]) << 8) | (unsigned(p[12]) << 16);
        } else if ((op == 0x2042 || op == 0x200c) && n >= 5) {
            flags = p[3] | ((unsigned)p[4] << 8);
        }
        linkEvent(1,op,handle,status,flags,(unsigned)n-3);return;
    }
    if(type!=4 || n<2)return;
    unsigned ev=p[0],handle=0,status=0,flags=0;
    if((ev==0x0e || ev==0x0f) && n>=6) {
        unsigned at=ev==0x0e?3:4,op=p[at]|unsigned(p[at+1])<<8;
        int d = diagOpcodeIndex(op);
        if (d >= 0) {
            __atomic_add_fetch(&native_bluetooth_opcode_stats[d][1], 1u, __ATOMIC_RELAXED);
            native_bluetooth_opcode_stats[d][2] = p[ev==0x0e?5:2];
        }
        if (!initializationOpcode(op) && !connectionOpcode(op)) return;
        if (op == 0x0c03 && ev == 0x0e && !p[5]) resetAclHandles();
        linkEvent(0,op,0,p[ev==0x0e?5:2],ev,(unsigned)n-2);return;
    }
    switch(ev) {
    case 0x03:case 0x05:case 0x06:case 0x08:case 0x59:
        if(n<5)return;
        status=p[2];handle=p[3]|unsigned(p[4])<<8;
        if (n >= 6 && (ev == 0x05 || ev == 0x08 || ev == 0x59)) flags = p[5];
        if (!status && ev == 0x03 && n == 13 && p[11] == 1) updateAclHandle(handle, true);
        if (!status && ev == 0x05) updateAclHandle(handle, false);
        break;
    case 0x01:case 0x02:case 0x22:case 0x2f:
        if (n < 3) return;
        flags = p[2];
        break;
    case 0x31:break;
    case 0x32:
        if(n<11)return;
        flags=p[8]|unsigned(p[9])<<8|unsigned(p[10])<<16;break;
    case 0x36:if(n<3)return;status=p[2];break;
    case 0x3e:
        if(n<6)return;
        flags=p[2];status=p[3];handle=p[4]|unsigned(p[5])<<8;
        if (!status && ((flags == 0x01 && n == 21) || (flags == 0x0a && n == 33) ||
            (flags == 0x29 && n == 36))) updateAclHandle(handle, true);
        break;
    default:return;
    }
    linkEvent(0,ev,handle,status,flags,(unsigned)n-2);
}
void wake(void *){__atomic_store_n(&bt.pending,1u,__ATOMIC_RELEASE);thread_wakeup((event_t)&bt.pending);}
void waitUntil(void *,uint64_t deadline) {
    if(__atomic_exchange_n(&bt.pending,0u,__ATOMIC_ACQ_REL))return;
    if(deadline==UINT64_MAX)assert_wait((event_t)&bt.pending,THREAD_UNINT);
    else {uint64_t absolute;nanoseconds_to_absolutetime(deadline,&absolute);assert_wait_deadline((event_t)&bt.pending,THREAD_UNINT,absolute);}
    if(__atomic_exchange_n(&bt.pending,0u,__ATOMIC_ACQ_REL))clear_wait(current_thread(),THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
}
uint32_t urd(void *,uint32_t reg){return bt.uart.va[reg/4];}
void uwr(void *,uint32_t reg,uint32_t value){bt.uart.va[reg/4]=value;barrier();}
uint32_t grd(void *,uint32_t reg){return bt.gcc.va[reg/4];}
void gwr(void *,uint32_t reg,uint32_t value){bt.gcc.va[reg/4]=value;barrier();}
void delay(void *,unsigned us){IODelay(us);}
void dmaBarrier(void *){barrier();}
void dmaSync(void *,const struct qbt_dma_buffer *buffer,size_t bytes,bool device,bool tx) {
    // Match the board's touch path: cached RAM behind the firmware bypass bank.
    if(bytes && (device || !tx)) {
        uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
        size_t line=4u<<((ctr>>16)&15);
        uintptr_t at=reinterpret_cast<uintptr_t>(buffer->bytes)&~(line-1);
        uintptr_t end=reinterpret_cast<uintptr_t>(buffer->bytes)+bytes;
        for(;at<end;at+=line) {
            if(tx)__asm__ volatile("dc cvac, %0"::"r"(at):"memory");
            else if(device)__asm__ volatile("dc civac, %0"::"r"(at):"memory");
            else __asm__ volatile("dc ivac, %0"::"r"(at):"memory");
        }
    }
    barrier();
}
uint32_t srd(void *,uint32_t reg){return bt.smmu.va[reg/4];}
void swr(void *,uint32_t reg,uint32_t value){bt.smmu.va[reg/4]=value;barrier();}
void irqMask(void *,bool masked) {
    if(bt.serial_irq)(void)armcpu_spi_mask(MARBLE_UART20_INTID,masked);
}
void serialIrq(void *){qbt_geni_irq(&bt.geni);}
void pin(unsigned gpio,uint32_t cfg,int output=-1) {
    if(output>=0)bt.tlmm.va[(gpio*4096+4)/4]=output?2:0;
    bt.tlmm.va[gpio*4096/4]=cfg;barrier();
}
void rxIrq(void *) {
    volatile uint32_t *r=bt.tlmm.va+kRx*4096/4;
    if(!(r[3]&1))return;
    /* Raw status stays on after the wake is disarmed, so every UART start bit latches it again, and each pin of the
     * shared TLMM summary line calls this handler. Only the armed interrupt is a wake. */
    if(!(r[2]&1)){native_bluetooth_ibs[5]=native_bluetooth_ibs[5]+1;return;}
    r[2]&=~1u;r[3]=0;barrier();
    native_bluetooth_ibs[7]=native_bluetooth_ibs[7]+1;
    __atomic_store_n(&bt.rx_wake,1u,__ATOMIC_RELEASE);wake(nullptr);
}
void disarmRxWake(){bt.tlmm.va[(kRx*4096+8)/4]&=~1u;bt.tlmm.va[(kRx*4096+12)/4]=0;pin(kRx,3u|(1u<<2));}
bool serialClock(bool enabled) {
    if(!marble_geni_uart20_vote(bt.gcc.va+0x62010/4,enabled))return false;
    if(!enabled){bt.clocked=false;return true;}
    for(unsigned i=0;i<1000;i++){if(!(grd(nullptr,0x2e610)&(1u<<31))){bt.clocked=true;return true;}IODelay(1);}
    return false;
}
size_t rxBytes(void *,const uint8_t *bytes,size_t n) {
    if(bt.loopback) {
        size_t count=sizeof(bt.loop_rx)-bt.loop_length;if(count>n)count=n;
        memcpy(bt.loop_rx+bt.loop_length,bytes,count);bt.loop_length+=(unsigned)count;
        return n;
    }
    if(bt.log>=2 && bt.initializing) {
        uint32_t at=__atomic_load_n(&native_bluetooth_boot_rx_length,__ATOMIC_RELAXED);
        size_t count=sizeof(native_bluetooth_boot_rx)-at;if(count>n)count=n;
        if(count) {
            memcpy(native_bluetooth_boot_rx+at,bytes,count);
            __atomic_store_n(&native_bluetooth_boot_rx_length,at+(uint32_t)count,__ATOMIC_RELEASE);
        }
        static char run[96];static unsigned runLength;
        for(size_t i=0;i<n;i++) {
            uint8_t c=bytes[i];
            if(c>=32 && c<127 && runLength<sizeof(run)-1){run[runLength++]=(char)c;continue;}
            if(runLength>=12 && memchr(run,' ',runLength)) {
                uint32_t at=native_bluetooth_boot_text_length;
                if(native_bluetooth_boot_text && at+runLength+1<8192) {
                    memcpy(native_bluetooth_boot_text+at,run,runLength);native_bluetooth_boot_text[at+runLength]='|';
                    __atomic_store_n(&native_bluetooth_boot_text_length,at+runLength+1,__ATOMIC_RELEASE);
                }
            }
            runLength=0;
        }
        uint32_t tail=__atomic_load_n(&native_bluetooth_boot_tail_length,__ATOMIC_RELAXED);
        for(size_t i=0;i<n;i++)native_bluetooth_boot_tail[(tail+i)%sizeof(native_bluetooth_boot_tail)]=bytes[i];
        __atomic_store_n(&native_bluetooth_boot_tail_length,tail+(uint32_t)n,__ATOMIC_RELEASE);
    }
    bt.rx_sequence+=n;return qbt_receive(bt.core,bytes,n);
}
size_t nativeRx(void *,const uint8_t *bytes,size_t n){return qbt_transport_receive(bytes,(uint32_t)n);}
size_t writeUart(void *,const uint8_t *p,size_t n){return qbt_geni_write(&bt.geni,p,n);}
bool drained(void *){return bt.gated || qbt_geni_drained(&bt.geni);}
int flow(void *,bool enabled){qbt_geni_set_flow(&bt.geni,enabled);return 0;}
void pump(void *) {
    if(bt.log>=2 && bt.initializing) {
        struct qbt_stats stats;qbt_get_stats(bt.core,&stats);
        native_bluetooth_stats[3]=stats.tx_bytes;native_bluetooth_stats[4]=stats.rx_bytes;
        native_bluetooth_boot_state[10]=(uint32_t)stats.tlv_acks|((uint32_t)stats.tlv_sent<<16);
        native_bluetooth_boot_state[11]=(uint32_t)stats.hardware_errors|((uint32_t)stats.last_hardware_error<<8)|((uint32_t)stats.tlv_final_status<<16);
    }
    if (__atomic_exchange_n(&bt.rx_wake, 0u, __ATOMIC_ACQ_REL) && bt.powered) {
        bt.rxWakeUntil = nowNs(nullptr) + kRxWakeGraceNs;
        qbt_rx_wake(bt.core);
        /* The GPIO consumed the first IBS wake byte while the UART was gated. It counts as received, so a clock stop
         * in progress (quiesce() pumps too) sees it and backs out. */
        const uint8_t wakeByte = 0xfd;
        bt.rx_sequence++;
        (void)qbt_receive(bt.core, &wakeByte, 1);
    }
    if(!bt.gated) {
        if(qbt_geni_service(&bt.geni))wake(nullptr);
        if(bt.geni.state==QBT_GENI_FAILED)qbt_fail(bt.core,bt.geni.error);
    }
}
int quiesce() {
    uint64_t end=nowNs(nullptr)+40000000ULL;
    for(;;) {
        int e=qbt_geni_quiesce(&bt.geni);if(!e)return 0;
        if(e!=-EINPROGRESS && e!=-EBUSY)return e;
        pump(nullptr);if(bt.geni.state==QBT_GENI_STOPPED)return 0;
        if(nowNs(nullptr)>=end)return -ETIMEDOUT;
        uint64_t next=qbt_geni_deadline(&bt.geni);if(next>end)next=end;waitUntil(nullptr,next);
    }
}
int clockVote(void *,bool enabled) {
    if(enabled) {
        if(!bt.gated)return 0;
        if(!serialClock(true))return -EIO;
        disarmRxWake();IODelay(10);bt.gated=false;
        return qbt_geni_resume(&bt.geni);
    }
    // Retain the UART receiver for the clock-gating comparison. IBS remains active.
    if (bt.keepUartClock || bt.aclHandleCount ||
        __atomic_load_n(&bt.rx_wake, __ATOMIC_ACQUIRE) || nowNs(nullptr) < bt.rxWakeUntil)
        return -EBUSY;
    if(bt.gated)return 0;
    uint64_t sequence=bt.rx_sequence;
    int e=quiesce();if(e)return e;
    if(sequence!=bt.rx_sequence || qbt_transport_tx_pending()) {qbt_geni_resume(&bt.geni);return -EBUSY;}
    volatile uint32_t *r=bt.tlmm.va+kRx*4096/4;
    r[2]=0;r[3]=0;pin(kRx,3u);
    r[2]=(3u<<5)|(2u<<2)|(1u<<4)|1u;barrier();
    if(!(r[1]&1) || (r[3]&1)) {disarmRxWake();qbt_geni_resume(&bt.geni);return -EBUSY;}
    /* Leave RTS ready so the controller can send its IBS wake indication. */
    uwr(nullptr,0x2ac,0x80000001u);
    bt.gated=true;
    if(!serialClock(false)){bt.gated=false;disarmRxWake();qbt_geni_resume(&bt.geni);return -EIO;}
    return 0;
}
int setRate(void *,uint32_t baud) {
    int e=quiesce();if(e)return e;
    uint32_t hz=0;struct marble_geni_clock_io io={nullptr,grd,gwr,delay};
    e=marble_geni_uart20_source(&io,baud,&hz);
    if(!e)e=qbt_geni_set_rate(&bt.geni,baud,hz,16);
    if(!e)e=qbt_geni_resume(&bt.geni);
    if(!e)bt.baud=baud;return e;
}
void *allocate(void *,size_t n){return IOMallocData(n);}
void release(void *,void *p,size_t n){IOFreeData(p,n);}
int firmware(void *,const char *name,const uint8_t **data,size_t *size) {
    uint8_t *bytes=nullptr;int e=marble_bt_firmware_read(name,&bytes,size);*data=bytes;return -e;
}
void firmwarePut(void *,const uint8_t *data,size_t size){marble_bt_firmware_release(const_cast<uint8_t *>(data),size);}
void log(void *,int level,const char *line){if(level<=3 || bt.log)printf("[bluetooth] %s\n",line);}
bool address() {
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    OSData *id=chosen?OSDynamicCast(OSData,chosen->getProperty("unique-chip-id")):nullptr;
    if(!id || id->getLength()<8){if(chosen)chosen->release();return false;}
    uint64_t hash=0xcbf29ce484222325ULL;
    static const char domain[]="unixnu-bluetooth";
    for(unsigned i=0;i<sizeof(domain)-1;i++)hash=(hash^(uint8_t)domain[i])*0x100000001b3ULL;
    const uint8_t *seed=static_cast<const uint8_t *>(id->getBytesNoCopy());
    bool nonzero=false;
    for(unsigned i=0;i<id->getLength();i++){nonzero|=seed[i]!=0;hash=(hash^seed[i])*0x100000001b3ULL;}
    bool published=false;
    if(nonzero) {
        for(unsigned i=0;i<6;i++)bt.address[i]=(uint8_t)(hash>>(i*8));
        bt.address[0]=(bt.address[0]&0xfe)|2;
        IORegistryEntry *node=IORegistryEntry::fromPath("/arm-io/bluetooth",gIODTPlane);
        OSData *encoding=node?OSDynamicCast(OSData,node->getProperty("transport-encoding")):nullptr;
        OSData *speed=node?OSDynamicCast(OSData,node->getProperty("transport-speed")):nullptr;
        uint32_t wire=0,baud=0;
        if(encoding && encoding->getLength()==4)memcpy(&wire,encoding->getBytesNoCopy(),4);
        if(speed && speed->getLength()==4)memcpy(&baud,speed->getBytesNoCopy(),4);
        if(node && wire==1 && baud==kOperatingBaud) {
            published=chosen->setProperty("mac-address-bluetooth0",bt.address,6) &&
                node->setProperty("local-mac-address",bt.address,6);
            IORegistryEntry *product=IORegistryEntry::fromPath("/product",gIODTPlane);
            if(product) {
                uint32_t one=1;
                if(!product->getProperty("bluetooth-le"))
                    product->setProperty("bluetooth-le",&one,sizeof(one));
                product->release();
            }
            if(published && !bt.radio) {
                IOService *radio=new IOService;
                if(radio && radio->init()) {
                    radio->setName("bluetooth");
                    published=radio->setProperty("device_type","bluetooth") &&
                        radio->setProperty("transport-encoding",encoding) &&
                        radio->setProperty("transport-speed",speed) &&
                        radio->setProperty("local-mac-address",bt.address,6);
                    IOService *provider=IOService::getPlatform();
                    if(published && provider && radio->attach(provider)) {
                        bt.radio=radio;radio->registerService();
                    } else {published=false;radio->release();}
                } else {published=false;if(radio)radio->release();}
            }
        }
        if(node)node->release();
    }
    chosen->release();return published;

}
int resources() {
    if(bt.resources)return 0;
    if(!map(bt.gcc,0x100000,0x80000) || !map(bt.uart,MARBLE_UART20_BASE,0x4000) ||
        !map(bt.wrapper,MARBLE_QUP2_BASE,0x2000) || !map(bt.tlmm,0xf100000,kTlmmBytes) || !map(bt.smmu,0x15000000,0x100000))return -ENOMEM;
    if(!address())return -ENOENT;
    const IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    if(!bt.dma)bt.dma=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,options,kDmaBytes,4096);
    if(!bt.dma)return -ENOMEM;
    IOByteCount contiguous=0;
    uint64_t pa=bt.dma->getPhysicalSegment(0,&contiguous,kIOMemoryMapperNone);
    if(!pa || contiguous<kDmaBytes)return -EIO;
    struct smmu_io io={nullptr,srd,swr};
    bt.domain=smmu_plan_bypass(&io,MARBLE_QUP2_SID,pa,kDmaBytes,78,120);
    const char *error=bt.domain.error?bt.domain.error:smmu_configure_bypass(&io,&bt.domain,MARBLE_QUP2_SID);
    if(error) {
        printf("[bluetooth dma] slot=%u bank=%u result=%s\n",bt.domain.slot,bt.domain.bank,error);
        return -EIO;
    }
    bt.dma_address=pa;
    printf("[bluetooth dma] bypass slot=%u bank=%u pa=%llx bytes=%u\n",bt.domain.slot,bt.domain.bank,pa,kDmaBytes);
    bt.resources=true;return 0;
}
int stopEngine() {
    irqMask(nullptr,true);uwr(nullptr,0xe1c,0);
    // Disable CTS flow control so a stalled controller cannot keep TX FIFO latched across reset.
    uwr(nullptr,0x25c,urd(nullptr,0x25c)|2u);
    if((urd(nullptr,0x40)&0x1001) || (urd(nullptr,0xe40)&3) || (urd(nullptr,0x800)&0x0fffffffu)) {
        // Abort both sequencers and reset DMA TX/RX FSMs before waiting for FIFO drain.
        uwr(nullptr,0x604,2);uwr(nullptr,0x634,2);
        uwr(nullptr,0xc58,1);uwr(nullptr,0xd58,1);
        unsigned i=0;
        for(;i<5000 && ((urd(nullptr,0x40)&0x1001) || (urd(nullptr,0xe40)&3));i++)IODelay(1);
        // M_CMD_ABORT clears G_M_ACTIVE while leaving orphaned words in SE_GENI_TX_FIFO.
        // Both callers hold BT_EN low, so with CTS masked we can flush the FIFO out directly.
        if((urd(nullptr,0x40)&0x1001)==0 && (urd(nullptr,0xe40)&3)==0 && (urd(nullptr,0x800)&0x0fffffffu)) {
            const uint32_t fifo=urd(nullptr,0x800);
            const uint32_t wc=fifo&0x0fffffffu;
            const uint32_t last=(fifo>>28)&7u;
            const uint32_t valid=wc?((wc-1u)*4u+(last?last:4u)):0u;
            const uint32_t flushBytes=valid<=256u?valid:256u;
            uwr(nullptr,0x618,UINT32_MAX);
            uwr(nullptr,0x270,flushBytes);
            uwr(nullptr,0x600,1u<<27);
            for(unsigned j=0;j<5000 && ((urd(nullptr,0x40)&1u) || (urd(nullptr,0x800)&0x0fffffffu));j++)IODelay(1);
            if(urd(nullptr,0x40)&1u) {
                uwr(nullptr,0x604,2);
                for(unsigned j=0;j<1000 && (urd(nullptr,0x40)&1u);j++)IODelay(1);
            }
            if(urd(nullptr,0x800)&0x0fffffffu) {
                // Fallback: force default protocol state if FIFO words remain.
                uwr(nullptr,0x20,1);
                for(unsigned j=0;j<500 && (urd(nullptr,0x800)&0x0fffffffu);j++)IODelay(1);
            }
        }
        if((urd(nullptr,0x40)&0x1001) || (urd(nullptr,0xe40)&3) || (urd(nullptr,0x800)&0x0fffffffu)) {
            bt.lastFault[0]=urd(nullptr,0x40);
            bt.lastFault[1]=urd(nullptr,0x800);
            bt.lastFault[2]=urd(nullptr,0xe40);
            bt.lastFault[3]=urd(nullptr,0x25c);
            printf("[bluetooth uart] stop timeout status=%x tx_fifo=%x dma=%x txcfg=%x\n",
                   bt.lastFault[0],bt.lastFault[1],bt.lastFault[2],bt.lastFault[3]);
            return -ETIMEDOUT;
        }
    }
    memset(bt.lastFault,0,sizeof(bt.lastFault));
    uwr(nullptr,0x618,UINT32_MAX);uwr(nullptr,0x648,UINT32_MAX);
    uwr(nullptr,0xc44,UINT32_MAX);uwr(nullptr,0xd44,UINT32_MAX);
    bt.geni.state=QBT_GENI_OFF;bt.geni.rx_busy=bt.geni.tx_busy=false;
    return 0;
}
uint32_t linePins() {
    static const uint8_t pins[]={76,77,78,79,kBtEnable,kSwCtrl};
    uint32_t bits=0;
    for(unsigned i=0;i<sizeof(pins);i++)bits|=(bt.tlmm.va[(pins[i]*4096u+4)/4]&1u)<<i;
    return bits;
}
int prepareEngine() {
    uint8_t *bytes=static_cast<uint8_t *>(bt.dma->getBytesNoCopy());
    struct qbt_dma_buffer tx={bytes,bt.dma_address,QBT_GENI_TX_SIZE},rx[QBT_GENI_RX_COUNT];
    for(unsigned i=0;i<QBT_GENI_RX_COUNT;i++)rx[i]={bytes+4096+i*QBT_GENI_RX_SIZE,bt.dma_address+4096+i*QBT_GENI_RX_SIZE,QBT_GENI_RX_SIZE};
    struct qbt_geni_ops ops={nullptr,urd,uwr,dmaBarrier,dmaSync,nowNs,irqMask,wake,rxBytes};
    int e=qbt_geni_prepare(&bt.geni,&ops,&tx,rx);if(e)return e;
    native_bluetooth_stats[14]=5;
    uint32_t hz;struct marble_geni_clock_io clocks={nullptr,grd,gwr,delay};
    e=marble_geni_uart20_source(&clocks,115200,&hz);if(e)return e;
    e=qbt_geni_set_rate(&bt.geni,115200,hz,16);if(e)return e;
    bt.baud=115200;return 0;
}
/* log-bluetooth=2, controller still in reset: GENI's internal loopback checks DMA,
 * cache maintenance and packing without the controller. Stats[30] holds received
 * length, bit 16 sent, bit 17 match; stats[31] the first received bytes. */
int loopbackCheck() {
    static const uint8_t pattern[16]={0x01,0x55,0xaa,0x00,0xff,0x04,0x0e,0x7e,0x81,0x42,0x24,0x18,0x10,0x20,0x40,0x80};
    uwr(nullptr,0x22c,3);bt.loopback=true;bt.loop_length=0;
    int e=qbt_geni_start(&bt.geni);
    size_t sent=e?0:qbt_geni_write(&bt.geni,pattern,sizeof(pattern));
    uint64_t end=nowNs(nullptr)+50000000ULL;
    while(sent && bt.loop_length<sizeof(pattern) && bt.geni.state==QBT_GENI_RUN && nowNs(nullptr)<end) {
        if(!qbt_geni_service(&bt.geni))IOSleep(1);
    }
    uint64_t first=0;memcpy(&first,bt.loop_rx,bt.loop_length<8?bt.loop_length:8);
    native_bluetooth_stats[31]=first;
    native_bluetooth_stats[30]=bt.loop_length|(sent?1u<<16:0)|(bt.loop_length==sizeof(pattern) && !memcmp(bt.loop_rx,pattern,sizeof(pattern))?1u<<17:0);
    /* Stopping exercises the same cancel path as a baud change. */
    e=bt.geni.state==QBT_GENI_RUN?quiesce():-EIO;
    bt.loopback=false;uwr(nullptr,0x22c,0);
    if(!e && bt.geni.state==QBT_GENI_STOPPED)return 0;
    e=stopEngine();if(e)return e;
    return prepareEngine();
}
int powerOn() {
    if(bt.powered)return 0;
    native_bluetooth_stats[14]=1;int e=resources();if(e)return e;
    native_bluetooth_stats[14]=2;
    e=marble_wcn_power_get(MARBLE_WCN_BLUETOOTH);if(e)return -e;
    bt.powered=true;bt.gated=true;
    native_bluetooth_stats[14]=3;
    /* The controller leaves reset with RTS low: UART function only after it has settled. */
    for(unsigned gpio=76;gpio<=79;gpio++)pin(gpio,gpio>=78?3u:1u);
    pin(kSwCtrl,1u);pin(kBtEnable,kBtEnableCfg,0);IOSleep(100);
    if(!marble_gcc_update32(bt.gcc.va+0x62018/4,0,1u))return -EIO;
    for(unsigned i=0;i<1000 && !(grd(nullptr,0)&(1u<<31));i++)IODelay(1);
    if(!(grd(nullptr,0)&(1u<<31)) || !serialClock(true))return -EIO;
    bt.gated=false;
    native_bluetooth_stats[11]=urd(nullptr,0x68);native_bluetooth_stats[12]=bt.wrapper.va[1];
    native_bluetooth_stats[13]=grd(nullptr,0x62010);native_bluetooth_stats[14]=4;
    if(bt.wrapper.va[1]<0x20050000)return -ENOTSUP;
    if(((urd(nullptr,0x68)>>8)&255)!=2)return -ENXIO;
    e=stopEngine();if(e)return e;
    e=prepareEngine();if(e)return e;
    if(!bt.serial_irq){e=armcpu_spi_attach(MARBLE_UART20_INTID,false,serialIrq,nullptr,nullptr,nullptr);if(e)return -EIO;bt.serial_irq=true;irqMask(nullptr,true);}
    if(!bt.wake_irq){e=armcpu_spi_share(240,rxIrq,nullptr);if(e)return -EIO;bt.wake_irq=true;}
    if(bt.log>=2){e=loopbackCheck();if(e)return e;}
    // Stock btpower asserts XO 100-200 us before BT_EN and holds it for 4-6 ms.
    pin(kXo,1u<<9,1);IODelay(200);
    pin(kBtEnable,kBtEnableCfg,1);IOSleep(5);
    pin(kXo,1u<<9,0);IOSleep(60);
    for(unsigned gpio=76;gpio<=79;gpio++)pin(gpio,(1u<<2)|(gpio>=78?3u:1u));
    disarmRxWake();
    e=qbt_geni_start(&bt.geni);if(e)return e;
    native_bluetooth_stats[14]=6;
    bt.initializing=true;
    if(bt.log>=2) {
        /* Bytes seen here precede the first command: controller output, not a reply. */
        for(unsigned i=0;i<20;i++){pump(nullptr);IOSleep(1);}
        native_bluetooth_boot_state[0]=linePins();
        native_bluetooth_boot_state[1]=__atomic_load_n(&native_bluetooth_boot_rx_length,__ATOMIC_ACQUIRE);
    }
    e=qbt_boot(bt.core,kOperatingBaud,bt.address);bt.initializing=false;
    if(e && bt.clocked) {
        bt.lastFault[0]=urd(nullptr,0x40);
        bt.lastFault[1]=urd(nullptr,0x800);
        bt.lastFault[2]=urd(nullptr,0xe40);
        bt.lastFault[3]=urd(nullptr,0x25c);
        printf("[bluetooth uart] boot err=%d st=%x fifo=%x dma=%x txcfg=%x rfr=%x m=%x s=%x tx=%x rx=%x\n",
               e,bt.lastFault[0],bt.lastFault[1],bt.lastFault[2],bt.lastFault[3],
               urd(nullptr,0x2ac),urd(nullptr,0x610),urd(nullptr,0x640),urd(nullptr,0xc40),urd(nullptr,0xd40));
    }
    {
        struct qbt_stats stats;qbt_get_stats(bt.core,&stats);
        native_bluetooth_boot_state[10]=(uint32_t)stats.tlv_acks|((uint32_t)stats.tlv_sent<<16);
        native_bluetooth_boot_state[11]=(uint32_t)stats.hardware_errors|((uint32_t)stats.last_hardware_error<<8)|((uint32_t)stats.tlv_final_status<<16);
    }
    if(bt.log>=2) {
        static const uint32_t regs[]={0x40,0x610,0x640,0xc40,0xd40,0x800,0xd54};
        native_bluetooth_boot_state[2]=linePins();
        for(unsigned i=0;i<7;i++)native_bluetooth_boot_state[3+i]=bt.clocked?urd(nullptr,regs[i]):0;
    }
    return e;
}
int powerOff() {
    if(!bt.powered)return 0;
    qbt_set_service(bt.core,false);bt.service=false;
    resetAclHandles();
    bt.rxWakeUntil = 0;
    int e=0;
    if(bt.geni.state!=QBT_GENI_OFF) {
        if(bt.gated){int resumed=clockVote(nullptr,true);if(!e)e=resumed;}
        if(bt.clocked){int shutdown=qbt_shutdown(bt.core);if(!e)e=shutdown;}
    }
    if(bt.clocked && bt.geni.state!=QBT_GENI_OFF){int stopped=quiesce();if(!e)e=stopped;}
    irqMask(nullptr,true);disarmRxWake();pin(kBtEnable,kBtEnableCfg,0);IOSleep(100);
    int retired=bt.clocked?stopEngine():0;if(!e)e=retired;
    if(!retired)bt.gated=serialClock(false);
    bt.powered=false;__atomic_store_n(&bt.rx_wake,0u,__ATOMIC_RELEASE);
    int released=marble_wcn_power_put(MARBLE_WCN_BLUETOOTH);if(!e)e=-released;
    return e;
}
int requestPower(void *,bool enabled) {
    uint32_t expected=0;
    const uint32_t request = enabled ? 1u : 2u;
    if (!__atomic_compare_exchange_n(&bt.power_request, &expected, request, false,
        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return expected == request ? 0 : EBUSY;
    linkEvent(2,1,0,0,enabled,0);
    wake(nullptr);return 0;
}
void powerResult(bool enabled,int error) {
    linkEvent(2,2,0,(unsigned)error,enabled,0);
    struct qbt_info info;qbt_get_info(bt.core,&info);
    native_bluetooth_stats[17]=info.product;native_bluetooth_stats[18]=info.soc;
    native_bluetooth_stats[19]=((uint32_t)info.rom<<16)|info.patch;
    if(enabled && !error)native_bluetooth_stats[14]=7;
    qbt_transport_power_result(enabled,error<0?-error:error,info.firmware,info.baud);
    native_bluetooth_stats[20]=(unsigned)bt.powered|((unsigned)bt.gated<<1)|((unsigned)bt.clocked<<2);
    native_bluetooth_stats[21]=marble_wcn_power_owners();
    native_bluetooth_stats[0]=error?3:enabled?2:0;native_bluetooth_stats[1]=(uint64_t)(int64_t)error;
    printf("[bluetooth] power=%u result=%d baud=%u\n",enabled,error,info.baud);
    if(error && bt.geni.error) {
        printf("[bluetooth uart] error=%d irq=%x/%x/%x/%x\n",bt.geni.error,bt.geni.fault_irq[0],bt.geni.fault_irq[1],bt.geni.fault_irq[2],bt.geni.fault_irq[3]);
    }
}
void sampleController() {
    struct qbt_stats stats;
    qbt_get_stats(bt.core, &stats);
    native_bluetooth_stats[2] = bt.baud;
    native_bluetooth_stats[3] = stats.tx_bytes;
    native_bluetooth_stats[4] = stats.rx_bytes;
    native_bluetooth_stats[5] = bt.geni.stats.interrupts;
    native_bluetooth_stats[6] = stats.timeouts;
    native_bluetooth_stats[7] = stats.clock_sleeps;
    native_bluetooth_stats[8] = bt.domain.slot;
    native_bluetooth_stats[9] = bt.domain.bank;
    native_bluetooth_stats[15] = bt.geni.stats.line_errors;
    native_bluetooth_stats[16] = bt.geni.stats.dma_errors;
    native_bluetooth_stats[20] = unsigned(bt.powered) | (unsigned(bt.gated) << 1) | (unsigned(bt.clocked) << 2);
    native_bluetooth_stats[21] = marble_wcn_power_owners();
    const bool hasGeniFault = bt.geni.fault_irq[0] || bt.geni.fault_irq[1] || bt.geni.fault_irq[2] || bt.geni.fault_irq[3];
    for (unsigned i = 0; i < 4; i++) native_bluetooth_stats[22 + i] = hasGeniFault ? bt.geni.fault_irq[i] : bt.lastFault[i];
    native_bluetooth_stats[26] = stats.malformed;
    native_bluetooth_stats[27] = stats.unmatched_events;
    native_bluetooth_stats[28] = bt.geni.stats.rx_dma;
    native_bluetooth_stats[29] = bt.geni.stats.tx_dma;
    native_bluetooth_ibs[0] = stats.wake_ind;
    native_bluetooth_ibs[1] = stats.wake_ack;
    native_bluetooth_ibs[2] = stats.sleep_ind;
    native_bluetooth_ibs[3] = stats.clock_reverts;
    native_bluetooth_ibs[4] = stats.tx_refused;
    native_bluetooth_ibs[6] = bt.geni.stats.cancel_timeouts;
    static_assert(QBT_DISCOVERY_COMMANDS == 5, "Update the discovery log ABI");
    for (unsigned i = 0; i < QBT_DISCOVERY_COMMANDS; i++) {
        native_bluetooth_discovery[i * 3] = stats.discovery.sent[i];
        native_bluetooth_discovery[i * 3 + 1] = stats.discovery.replied[i];
        native_bluetooth_discovery[i * 3 + 2] = stats.discovery.status[i];
    }
    native_bluetooth_discovery[15] = stats.discovery.inquiry_results;
    native_bluetooth_discovery[16] = stats.discovery.le_reports;
    native_bluetooth_discovery[17] = stats.discovery.le_extended_reports;
}
void sleepQuiesceOnWorker() {
    if (!bt.sleep_quiesced) {
        if (bt.powered) {
            if (!bt.gated) {
                int ce = clockVote(nullptr, false);
                if (ce == 0) {
                    bt.sleep_gated_by_us = true;
                } else {
                    if (bt.geni.state == QBT_GENI_RUN) (void)quiesce();
                    irqMask(nullptr, true);
                    uwr(nullptr, 0x2ac, 0x80000001u);
                    if (bt.clocked && serialClock(false)) bt.gated = true;
                    bt.sleep_gated_by_us = true;
                }
            } else {
                bt.sleep_gated_by_us = false;
            }
        }
        bt.sleep_quiesced = true;
    }
    __atomic_store_n(&bt.sleep_acked, __atomic_load_n(&bt.sleep_seq, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}
void sleepResumeOnWorker() {
    if (!bt.sleep_quiesced) return;
    bt.sleep_quiesced = false;
    if (!bt.powered) { bt.sleep_gated_by_us = false; return; }
    if (bt.sleep_gated_by_us) {
        bt.sleep_gated_by_us = false;
        if (bt.gated) (void)clockVote(nullptr, true);
        else if (bt.geni.state == QBT_GENI_STOPPED) (void)qbt_geni_resume(&bt.geni);
        irqMask(nullptr, false);
    }
}
void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "marble-bluetooth");
    native_bluetooth_stats[10] = 2;
    /* Publish /chosen/mac-address-bluetooth0, /arm-io/bluetooth/local-mac-address,
     * and IOService("bluetooth") before MobileGestalt caches capabilities. */
    (void)address();
    const uint64_t addonDeadline = nowNs(nullptr) + 30000000000ULL;
    int addon;
    while ((addon = __atomic_load_n(&marble_addon_install_result, __ATOMIC_ACQUIRE)) == 0 &&
           nowNs(nullptr) < addonDeadline) waitUntil(nullptr, addonDeadline);
    int error = addon < 0 ? -addon : addon == 0 ? ETIMEDOUT : address() ? 0 : ENOENT;
    if (error) {
        native_bluetooth_stats[0] = 3;
        native_bluetooth_stats[1] = (uint64_t)(int64_t)-error;
        printf("[bluetooth] configuration error=%d\n", error);
        return;
    }
    native_bluetooth_stats[10] = 3;
    struct qbt_platform ops={nullptr,allocate,release,nowNs,writeUart,drained,setRate,flow,clockVote,pump,waitUntil,nativeRx,firmware,firmwarePut,log,traceHci,QBT_WCN6855};
    bt.core = qbt_create(&ops);
    if (!bt.core) error = ENOMEM;
    struct qbt_transport_ops transport = {nullptr, wake, requestPower};
    if (!error) error = qbt_transport_init(&transport, kOperatingBaud);
    if (error) {
        if (bt.core) qbt_destroy(bt.core);
        native_bluetooth_stats[0] = 3;
        native_bluetooth_stats[1] = (uint64_t)(int64_t)-error;
        printf("[bluetooth] transport error=%d\n", error);
        return;
    }
    native_bluetooth_stats[0] = 0;
    native_bluetooth_stats[10] = 4;
    printf("[bluetooth] UART.SK registered, awaiting native session\n");
    uint64_t closeAt = 0;
    uint64_t lastSession = 0;
    for (;;) {
        if (__atomic_load_n(&bt.sleep_requested, __ATOMIC_ACQUIRE)) {
            sleepQuiesceOnWorker();
            waitUntil(nullptr, UINT64_MAX);
            continue;
        }
        if (bt.sleep_quiesced) sleepResumeOnWorker();
        const uint32_t command = __atomic_exchange_n(&bt.power_request, 0u, __ATOMIC_ACQ_REL);
        if (command) {
            const bool enabled = command == 1;
            error = enabled ? powerOn() : powerOff();
            if (error && enabled) (void)powerOff();
            powerResult(enabled, error);
            closeAt = bt.powered && !bt.service ? nowNs(nullptr) + kStartupGraceNs : 0;
            if (!bt.powered) lastSession = 0;
        }
        if (bt.powered) {
            const uint64_t session = qbt_transport_session();
            if (session && lastSession && session != lastSession) {
                /* The new socket may have queued its first HCI command while
                 * the old radio still has replies in flight. Drain and reset
                 * the old controller before attaching the new RX/TX queues. */
                (void)qbt_transport_bind_session(0);
                error = powerOff();
                if (!error) error = powerOn();
                if (error && bt.powered) (void)powerOff();
                powerResult(true, error);
                lastSession = 0;
                closeAt = bt.powered ? nowNs(nullptr) + kStartupGraceNs : 0;
                continue;
            }
            if (session && !bt.service && qbt_transport_bind_session(session)) {
                qbt_set_service(bt.core, true);
                bt.service = true;
                lastSession = session;
                closeAt = 0;
            } else if (!session && bt.service) {
                (void)qbt_transport_bind_session(0);
                qbt_set_service(bt.core, false);
                bt.service = false;
                closeAt = nowNs(nullptr) + kDisconnectGraceNs;
            }
            pump(nullptr);
            uint32_t wantCoex = __atomic_load_n(&bt.awdl_coex_want, __ATOMIC_ACQUIRE);
            if (wantCoex != bt.awdl_coex_applied) {
                bt.awdl_coex_applied = wantCoex;
                qbt_set_wifi_coex(bt.core, wantCoex != 0);
            }
            uint8_t tx[2048];
            const size_t room = qbt_transmit_capacity(bt.core);
            const uint32_t count = room ? qbt_transport_tx_take(tx, room < sizeof(tx) ? (uint32_t)room : sizeof(tx)) : 0;
            if (count && qbt_transmit(bt.core, tx, count)) qbt_fail(bt.core, -EIO);
            qbt_step(bt.core);
            if (!bt.gated && bt.geni.state == QBT_GENI_RUN) {
                const uint32_t st = urd(nullptr, 0x40);
                const uint32_t fifo = urd(nullptr, 0x800);
                const uint32_t wc = fifo & 0x0fffffffu;
                const uint64_t nowT = nowNs(nullptr);
                if (wc && (wc == bt.lastFifoWc)) {
                    const uint64_t limit = (!bt.geni.tx_busy && !(st & 1u)) ? 200000000ULL : 1500000000ULL;
                    if (!bt.txStallSinceNs) {
                        bt.txStallSinceNs = nowT;
                        bt.txStallDeadlineNs = nowT + limit;
                    } else if (nowT - bt.txStallSinceNs >= limit) {
                        bt.lastFault[0] = st;
                        bt.lastFault[1] = fifo;
                        bt.lastFault[2] = urd(nullptr, 0xe40);
                        bt.lastFault[3] = urd(nullptr, 0x25c);
                        bt.txStallSinceNs = 0;
                        bt.txStallDeadlineNs = 0;
                        qbt_fail(bt.core, -ETIMEDOUT);
                    } else {
                        bt.txStallDeadlineNs = bt.txStallSinceNs + limit;
                    }
                } else {
                    bt.lastFifoWc = wc;
                    bt.txStallSinceNs = 0;
                    bt.txStallDeadlineNs = 0;
                }
            } else {
                bt.lastFifoWc = 0;
                bt.txStallSinceNs = 0;
                bt.txStallDeadlineNs = 0;
            }
            struct qbt_info info;
            qbt_get_info(bt.core, &info);
            const bool due = closeAt && nowNs(nullptr) >= closeAt && !qbt_transport_connected();
            if (info.state == 3 || bt.geni.state == QBT_GENI_FAILED || due) {
                error = info.state == 3 ? info.error : bt.geni.error;
                const int cleanup = powerOff();
                powerResult(false, error ? error : cleanup);
                closeAt = 0;
                lastSession = 0;
            }
        }
        sampleController();
        uint64_t deadline = bt.powered ? qbt_deadline(bt.core) : UINT64_MAX;
        const uint64_t serialDeadline = bt.powered && !bt.gated ? qbt_geni_deadline(&bt.geni) : UINT64_MAX;
        if (serialDeadline < deadline) deadline = serialDeadline;
        if (bt.powered && bt.rxWakeUntil > nowNs(nullptr) && bt.rxWakeUntil < deadline)
            deadline = bt.rxWakeUntil;
        if (bt.powered && bt.txStallDeadlineNs && bt.txStallDeadlineNs < deadline)
            deadline = bt.txStallDeadlineNs;
        if (closeAt && closeAt < deadline) deadline = closeAt;
        if (!deadline) {
            thread_yield_to_preemption();
            continue;
        }
        waitUntil(nullptr, deadline);
    }
}
}
extern "C" void native_marble_bluetooth_addon_ready(void) {
    wake(nullptr);
}
static int qbt_diag_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    constexpr size_t kBufSize = 8192;
    char *buf = static_cast<char *>(IOMallocData(kBufSize));
    if (!buf) return ENOMEM;
    size_t pos = 0;
    auto emit = [&](const char *fmt, ...) {
        if (pos >= kBufSize) return;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf + pos, kBufSize - pos, fmt, ap);
        va_end(ap);
        if (n > 0) pos += (size_t)n < kBufSize - pos ? (size_t)n : kBufSize - 1 - pos;
    };
    emit("stats:");
    for (unsigned i = 0; i < 32; ++i) emit(" [%u]=%llu", i, (unsigned long long)native_bluetooth_stats[i]);
    emit("\nactivity: %u %u %u %u\n",
         qbt_transport_activity[0], qbt_transport_activity[1],
         qbt_transport_activity[2], qbt_transport_activity[3]);
    emit("ibs:");
    for (unsigned i = 0; i < 8; ++i) emit(" %llu", (unsigned long long)native_bluetooth_ibs[i]);
    emit("\ndiscovery:");
    for (unsigned i = 0; i < 18; ++i) emit(" %u", native_bluetooth_discovery[i]);
    emit("\nboot_state:");
    for (unsigned i = 0; i < 12; ++i) emit(" %#x", native_bluetooth_boot_state[i]);
    emit("\nacl: rx=%llu/%llu tx=%llu/%llu\nopcodes:",
         (unsigned long long)native_bluetooth_acl_stats[0], (unsigned long long)native_bluetooth_acl_stats[1],
         (unsigned long long)native_bluetooth_acl_stats[2], (unsigned long long)native_bluetooth_acl_stats[3]);
    for (unsigned i = 0; i < 16; ++i) {
        if (native_bluetooth_opcode_stats[i][0] || native_bluetooth_opcode_stats[i][1])
            emit(" %#x(tx=%u,rx=%u,st=%#x,last=%u)", kDiagOpcodes[i],
                 native_bluetooth_opcode_stats[i][0], native_bluetooth_opcode_stats[i][1],
                 native_bluetooth_opcode_stats[i][2], native_bluetooth_opcode_stats[i][3]);
    }
    emit("\n");
    uint32_t total = __atomic_load_n(&native_bluetooth_link_event_count, __ATOMIC_ACQUIRE);
    emit("events_total=%u\n", total);
    uint32_t l2043 = __atomic_load_n(&native_bluetooth_last_2043_len, __ATOMIC_ACQUIRE);
    if (l2043) {
        emit("cmd_2043(%u):", l2043);
        for (uint32_t i = 0; i < l2043; ++i)
            emit(" %02x", native_bluetooth_last_2043[i]);
        emit("\n");
    }
    uint32_t start = total > 64 ? total - 64 : 0;
    for (uint32_t seq = start + 1; seq <= total; ++seq) {
        volatile uint64_t *row = native_bluetooth_link_events[(seq - 1) % 128];
        if (row[0] != seq) continue;
        emit("ev %llu d=%llu op=%#llx h=%#llx st=%#llx fl=%#llx len=%llu\n",
             (unsigned long long)row[0], (unsigned long long)row[2], (unsigned long long)row[3],
             (unsigned long long)row[4], (unsigned long long)row[5], (unsigned long long)row[6],
             (unsigned long long)row[7]);
    }
    int error = SYSCTL_OUT(req, buf, pos + 1);
    IOFreeData(buf, kBufSize);
    return error;
}
SYSCTL_PROC(_kern, OID_AUTO, qbt_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, qbt_diag_sysctl, "A", "QcaBluetooth diagnostics");
extern "C" void marble_bt_set_awdl_coex(int active) {
    __atomic_store_n(&bt.awdl_coex_want, active ? 1u : 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&bt.started, __ATOMIC_ACQUIRE)) wake(nullptr);
}
extern "C" void marble_bt_sleep_quiesce(void) {
    if (!__atomic_load_n(&bt.started, __ATOMIC_ACQUIRE)) return;
    const uint32_t already = __atomic_exchange_n(&bt.sleep_requested, 1u, __ATOMIC_ACQ_REL);
    const uint32_t seq = already ? __atomic_load_n(&bt.sleep_seq, __ATOMIC_ACQUIRE)
                                 : __atomic_add_fetch(&bt.sleep_seq, 1u, __ATOMIC_ACQ_REL);
    wake(nullptr);
    for (unsigned i = 0; i < 60u; ++i) {
        if ((int32_t)(__atomic_load_n(&bt.sleep_acked, __ATOMIC_ACQUIRE) - seq) >= 0) break;
        IOSleep(5);
    }
}
extern "C" void marble_bt_sleep_resume(void) {
    __atomic_store_n(&bt.sleep_requested, 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&bt.started, __ATOMIC_ACQUIRE)) wake(nullptr);
}
struct proc;
extern "C" {
void proc_iterate(unsigned,int (*)(struct proc *,void *),void *,int (*)(struct proc *,void *),void *);
int proc_pid(struct proc *);
}
int processSeen(struct proc *process,void *found) {
    static const char *const names[]={"bluetoothd","BlueTool"};
    const char *name=proc_best_name(process);
    for(unsigned i=0;name && i<2;i++)if(!strcmp(name,names[i]))static_cast<int *>(found)[i]=proc_pid(process);
    return 0;
}
void processWatch(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"marble-bluetooth-procs");
    for(;;) {
        int found[2]={0,0};
        proc_iterate(1u|4u,processSeen,found,nullptr,nullptr);
        for(unsigned i=0;i<2;i++) {
            if(found[i] && (uint32_t)found[i]!=native_bluetooth_processes[i*2])native_bluetooth_processes[i*2+1]=native_bluetooth_processes[i*2+1]+1;
            native_bluetooth_processes[i*2]=(uint32_t)found[i];
        }
        IOSleep(2000);
    }
}
extern "C" void native_marble_bluetooth_start(void) {
    unsigned enabled=0;
    if(!PE_parse_boot_argn("qbt",&enabled,sizeof(enabled)))
        PE_parse_boot_argn("bluetooth",&enabled,sizeof(enabled));
    if(!enabled)return;
    uint32_t expected=0;if(!__atomic_compare_exchange_n(&bt.started,&expected,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;
    native_bluetooth_stats[0]=1;
    native_bluetooth_stats[10]=1;
    PE_parse_boot_argn("log-bluetooth",&bt.log,sizeof(bt.log));
    PE_parse_boot_argn("qbt-keep-uart-clock", &bt.keepUartClock, sizeof(bt.keepUartClock));
    if(bt.log>=2)native_bluetooth_boot_text=static_cast<char *>(IOMallocData(8192));
    thread_t thread=nullptr;
    if(kernel_thread_start(worker,nullptr,&thread)==KERN_SUCCESS)thread_deallocate(thread);
    else native_bluetooth_stats[0]=3;
    if(bt.log>=2 && kernel_thread_start(processWatch,nullptr,&thread)==KERN_SUCCESS)thread_deallocate(thread);
}
