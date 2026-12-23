// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8475 SLPI sensor DSP bring-up for Xiaomi Pad 6 Pro (liuqin):
// Boots slpi.mdt (PAS 12, slpi_mem 0x88000000 + 0x1900000, meta in cvp_mem 0x9ee00000 + 0x100000),
// brings up GLINK + QRTR + minimal pd-mapper (msm/slpi/{root_pd,sensor_pd} instance 90) + FastRPC
// apps_std reverse-tunnel (SID 0x541/0x543, seeded from native_slpi_sensors_fs), discovers Qualcomm
// SSC (QMI service 400), and streams accel (10 Hz) + ambient_light (on-change).
//
// Shares SMEM TCSR mutex and AOSS QMP mailbox with AdspProbe.cpp (which already votes lcx/lmx).
// Boot arg: slpi=0 disables; default is slpi=4 (full bring-up + continuous accel/ALS telemetry).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>

extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "SmmuBypass.h"
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
int sheng_adsp_shared_ready(void);
int sheng_adsp_smem_lock(void);
void sheng_adsp_smem_unlock(void);
int sheng_adsp_slpi_load_state(int on);
void native_liuqin_scm_lock(void);
void native_liuqin_scm_unlock(void);
void native_liuqin_pas_lock(void);
void native_liuqin_pas_unlock(void);
extern const uint8_t native_slpi_sensors_fs[] __attribute__((weak_import));
extern const uint32_t native_slpi_sensors_fs_size __attribute__((weak_import));
}

#include "AppsSmmuLock.h"
#include "SlpiStd.h"

// Telemetry exported to BootLog.c:
// [0] stage (1..26 boot, 30 glink, 31 fastrpc, 32 ssc, 33 accel live; <0 failed step)
// [1] last error / rc
// [2] slave-kernel SMP2P bits
// [3] FastRPC apps_std calls served
// [4] FastRPC apps_std seed files mounted
// [5] FastRPC apps_std missing files count
// [6] SSC sensor mask (bit 0 accel, bit 1 als, bit 2 gyro)
// [7] accel samples received
// [8] latest raw accel X (mm/s^2)
// [9] latest raw accel Y (mm/s^2)
// [10] latest raw accel Z (mm/s^2)
// [11] latest ALS lux_milli
// [12] ALS samples received
// [13] last SCM x0
// [14] last SCM x1
// [15] GLINK rx messages count
extern "C" {
volatile int32_t native_slpi_stats[16];
char native_slpi_text[96];
}

namespace {

constexpr uint64_t kSmem = 0x80900000ull, kSmemSize = 0x200000ull;
constexpr uint64_t kIpcc = 0x0ed18000ull;
constexpr uint64_t kAppsSmmu = 0x15000000ull, kAppsSmmuSize = 0x100000ull;
constexpr uint64_t kSlpiBase = 0x88000000ull, kSlpiSize = 0x1900000ull;
constexpr uint64_t kMetaBase = 0x9ee00000ull, kMetaSize = 0x100000ull;
constexpr uint64_t kFrpcBufPa = 0x9ee00000ull + 0x100000ull, kFrpcBufSize = 0x100000ull;

constexpr uint32_t kPas = 12, kRemote = 3;
constexpr uint32_t kItemIn = 481, kItemOut = 430, kItemCrash = 424;
constexpr uint32_t kIpccSlpi = 4;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1;

constexpr uint32_t kQrtrNodeApps = 1, kQrtrPortCtrl = 0xfffffffeu;
constexpr uint32_t kSlpiNode = 9, kPdmPort = 0x4000;
constexpr uint32_t kSnsService = 400, kSnsClientPort = 0x4004;
constexpr uint64_t kSuid = 0xababababababababULL;

struct Win {
    IOMemoryMap *map;
    volatile uint8_t *va;
};

bool mapWin(Win &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmapWin(Win &w) {
    if (w.map) w.map->release();
    w = {};
}
uint32_t rd(const Win &w, uint64_t at) {
    return *reinterpret_cast<const volatile uint32_t *>(w.va + at);
}
void wr(const Win &w, uint64_t at, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(w.va + at) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

void setStage(int s) { native_slpi_stats[0] = s; }
void setFail(int s, int err) {
    native_slpi_stats[1] = err;
    native_slpi_stats[0] = -s;
}
void setNote(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof native_slpi_text - 1; ++at) native_slpi_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof native_slpi_text - 1; ++i) native_slpi_text[at++] = text[i];
    native_slpi_text[at] = 0;
}

// IEEE-754 binary32 -> value * 1000 using integer math only (soft-float kernel).
int32_t milliFromF32(uint32_t bits) {
    const uint32_t expRaw = (bits >> 23) & 0xffu;
    if (expRaw == 0u || expRaw == 0xffu) return 0;
    const int32_t e = int32_t(expRaw) - 127;
    if (e < -20) return 0;
    if (e > 20) return (bits >> 31) ? -2000000000 : 2000000000;
    const uint64_t m = uint64_t(bits & 0x7fffffu) | 0x800000ull;
    const uint64_t scaled = m * 1000ull;
    uint64_t v = (e >= 23) ? (scaled << (e - 23)) : (scaled >> (23 - e));
    if (v > 2000000000ull) v = 2000000000ull;
    return (bits >> 31) ? -int32_t(v) : int32_t(v);
}

struct ScmResult { int64_t x0; uint64_t x1; };
ScmResult scm(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c) {
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 200; ++busy) {
        native_liuqin_scm_lock();
        uint64_t function = qcom_scm_fn(QCOM_SCM_SVC_PIL, command), session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = arginfo, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = c, x5 __asm__("x5") = 0, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            function = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        native_liuqin_scm_unlock();
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    native_slpi_stats[13] = (int32_t)result.x0;
    native_slpi_stats[14] = (int32_t)result.x1;
    return result;
}
bool scmOk(const ScmResult &r) { return r.x0 == 0 && r.x1 == 0; }

// ---- Shared hardware state ----
Win gSmemW, gIpcc;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
QcomGlink gGlink;
QcomGlinkChannel *gIpcrtr;
uint8_t *gIpcrtrStore;
bool gGlinkOn, gHelloSent, gInGlinkPoll;
uint32_t gSlpiMode = 4;

void ring(uint32_t client, uint32_t signal) {
    wr(gIpcc, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));
}
void kickGlink(void *) { ring(kIpccSlpi, QCOM_IPCC_SIGNAL_GLINK_QMP); }

volatile uint8_t *smemItem(uint16_t id, uint32_t *size) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}

void readCrash() {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof text - 1 && n < size; ++n) {
        const char c = char(gSmemW.va[at + n]);
        if (!c) break;
        text[n] = (c >= 32 && c < 127) ? c : '.';
    }
    text[n] = 0;
    if (n) setNote("crash:", text);
}

bool slaveBits(uint32_t *bits) {
    if (!gP2p.in) {
        volatile uint8_t *in = smemItem(kItemIn, nullptr);
        if (!in || qcom_smp2p_check_in(reinterpret_cast<volatile uint32_t *>(in), 0, kRemote)) return false;
        gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
    }
    const int index = qcom_smp2p_find_in(&gP2p, "slave-kernel");
    if (index < 0) return false;
    *bits = qcom_smp2p_in_value(&gP2p, index);
    return true;
}

void glinkService();

// ---- QRTR + pd-mapper ----
struct PendingResume { uint32_t dstNode, dstPort, srcPort; uint32_t payload[5]; bool valid; };
PendingResume gPendingResumes[8];

int qrtrSend(uint32_t type, uint32_t dstNode, uint32_t dstPort, uint32_t srcPort, const uint8_t *payload, uint32_t len) {
    static uint8_t pkt[32 + 512];
    if (len > 512 || !gIpcrtr) return QcomGlinkTooBig;
    uint32_t h[8] = {1, type, kQrtrNodeApps, srcPort, 0, len, dstNode, dstPort};
    memcpy(pkt, h, 32);
    memcpy(pkt + 32, payload, len);
    const uint32_t total = (32 + len + 3) & ~3u;
    for (uint32_t i = 32 + len; i < total; ++i) pkt[i] = 0;
    return qcom_glink_send(&gGlink, gIpcrtr, pkt, total);
}

void flushPendingResumes() {
    for (unsigned i = 0; i < 8; ++i) {
        if (!gPendingResumes[i].valid) continue;
        const int rc = qrtrSend(7, gPendingResumes[i].dstNode, gPendingResumes[i].dstPort,
                                gPendingResumes[i].srcPort,
                                reinterpret_cast<const uint8_t *>(gPendingResumes[i].payload),
                                sizeof gPendingResumes[i].payload);
        if (rc == QcomGlinkOk) gPendingResumes[i].valid = false;
        else if (rc == QcomGlinkAgain) break;
        else gPendingResumes[i].valid = false;
    }
}

void qrtrSendHello() {
    uint32_t pkt[8 + 5] = {};
    pkt[0] = 1; pkt[1] = 2;
    pkt[2] = kQrtrNodeApps; pkt[3] = kQrtrPortCtrl;
    pkt[5] = 20;
    pkt[6] = 0xffffffffu; pkt[7] = kQrtrPortCtrl;
    pkt[8] = 2;
    gHelloSent = qcom_glink_send(&gGlink, gIpcrtr, pkt, sizeof pkt) == QcomGlinkOk;
}

void pdmAnnounce() {
    uint32_t c[5] = {4, 0x40, 0x101, kQrtrNodeApps, kPdmPort};
    (void)qrtrSend(4, kSlpiNode, kQrtrPortCtrl, kQrtrPortCtrl, reinterpret_cast<const uint8_t *>(c), sizeof c);
}

void pdmHandle(uint32_t srcNode, uint32_t srcPort, const uint8_t *q, uint32_t n) {
    if (n < 7) return;
    const uint8_t type = q[0];
    const uint16_t txn = uint16_t(q[1] | (q[2] << 8)), msg = uint16_t(q[3] | (q[4] << 8)), len = uint16_t(q[5] | (q[6] << 8));
    if (type != 0 || 7u + len > n) return;
    char name[80] = "";
    for (uint32_t at = 7; at + 3 <= 7u + len;) {
        const uint8_t t = q[at];
        const uint16_t l = uint16_t(q[at + 1] | (q[at + 2] << 8));
        if (at + 3 + l > 7u + len) break;
        if (t == 0x01) {
            const uint32_t k = l < sizeof name - 1 ? l : sizeof name - 1;
            memcpy(name, q + at + 3, k);
            name[k] = 0;
        }
        at += 3 + l;
    }
    uint8_t r[256];
    uint32_t o = 7;
    auto tlv = [&](uint8_t t, const uint8_t *v, uint16_t l) {
        r[o] = t; r[o + 1] = uint8_t(l); r[o + 2] = uint8_t(l >> 8);
        memcpy(r + o + 3, v, l);
        o += 3 + l;
    };
    const uint8_t ok[4] = {0, 0, 0, 0};
    tlv(0x02, ok, 4);
    const bool ours = msg == 0x21 && !strcmp(name, "tms/servreg");
    const uint16_t total = ours ? 2 : 0, rev = 1;
    if (msg == 0x21) {
        tlv(0x10, reinterpret_cast<const uint8_t *>(&total), 2);
        tlv(0x11, reinterpret_cast<const uint8_t *>(&rev), 2);
        uint8_t list[128];
        uint32_t L = 0;
        list[L++] = uint8_t(total);
        static const char *const doms[2] = {"msm/slpi/root_pd", "msm/slpi/sensor_pd"};
        for (unsigned k = 0; ours && k < 2; ++k) {
            const uint32_t dl = uint32_t(strlen(doms[k])), inst = 90, data = 0;
            list[L++] = uint8_t(dl);
            memcpy(list + L, doms[k], dl); L += dl;
            memcpy(list + L, &inst, 4); L += 4;
            list[L++] = 0;
            memcpy(list + L, &data, 4); L += 4;
        }
        tlv(0x12, list, uint16_t(L));
    }
    r[0] = 2; r[1] = uint8_t(txn); r[2] = uint8_t(txn >> 8); r[3] = uint8_t(msg); r[4] = uint8_t(msg >> 8);
    r[5] = uint8_t(o - 7); r[6] = uint8_t((o - 7) >> 8);
    (void)qrtrSend(1, srcNode, srcPort, kPdmPort, r, o);
}

// ---- SSC (QMI 400) protobuf sensor client ----
uint32_t gSnsNode = 0xffffffffu, gSnsPort, gSnsTxn = 0x100, gSnsStage;
uint64_t gSnsNextMs;
uint64_t gAccelLo, gAccelHi, gAlsLo, gAlsHi, gGyroLo, gGyroHi;
bool gAccelFound, gAccelOn, gAlsFound, gAlsOn, gGyroFound;
uint32_t gAccel[3], gAls[2];

struct Pb { uint8_t b[400]; uint32_t n; bool bad; };
void pbByte(Pb &p, uint8_t v) { if (p.n < sizeof p.b) p.b[p.n++] = v; else p.bad = true; }
void pbVar(Pb &p, uint64_t v) { do { uint8_t c = v & 0x7f; v >>= 7; pbByte(p, uint8_t(c | (v ? 0x80 : 0))); } while (v); }
void pbKey(Pb &p, uint32_t f, uint32_t w) { pbVar(p, (uint64_t(f) << 3) | w); }
void pbF32(Pb &p, uint32_t f, uint32_t v) { pbKey(p, f, 5); for (int i = 0; i < 4; ++i) pbByte(p, uint8_t(v >> (8 * i))); }
void pbF64(Pb &p, uint32_t f, uint64_t v) { pbKey(p, f, 1); for (int i = 0; i < 8; ++i) pbByte(p, uint8_t(v >> (8 * i))); }
void pbBytes(Pb &p, uint32_t f, const uint8_t *d, uint32_t l) { pbKey(p, f, 2); pbVar(p, l); for (uint32_t i = 0; i < l; ++i) pbByte(p, d[i]); }
void pbVarField(Pb &p, uint32_t f, uint64_t v) { pbKey(p, f, 0); pbVar(p, v); }

struct PbIn { const uint8_t *d; uint32_t n, at; };
bool pbNext(PbIn &in, uint32_t &field, uint32_t &wire, uint64_t &val, const uint8_t *&ptr, uint32_t &len) {
    auto var = [&](uint64_t &v) {
        v = 0;
        for (int sh = 0; sh < 64; sh += 7) {
            if (in.at >= in.n) return false;
            const uint8_t c = in.d[in.at++];
            v |= uint64_t(c & 0x7f) << sh;
            if (!(c & 0x80)) return true;
        }
        return false;
    };
    if (in.at >= in.n) return false;
    uint64_t key;
    if (!var(key)) return false;
    field = uint32_t(key >> 3); wire = uint32_t(key & 7); ptr = nullptr; len = 0; val = 0;
    if (wire == 0) return var(val);
    if (wire == 1 || wire == 5) {
        const uint32_t k = wire == 1 ? 8 : 4;
        if (in.at + k > in.n) return false;
        for (uint32_t i = 0; i < k; ++i) val |= uint64_t(in.d[in.at + i]) << (8 * i);
        in.at += k;
        return true;
    }
    if (wire == 2) {
        uint64_t l;
        if (!var(l) || in.at + l > in.n) return false;
        ptr = in.d + in.at; len = uint32_t(l); in.at += uint32_t(l);
        return true;
    }
    return false;
}

bool snsSend(uint64_t lo, uint64_t hi, uint32_t msgId, const uint8_t *msg, uint32_t msgLen) {
    if (gSnsNode == 0xffffffffu) return false;
    static Pb uid, cfg, body, req;
    uid.n = 0; uid.bad = false;
    cfg.n = 0; cfg.bad = false;
    body.n = 0; body.bad = false;
    req.n = 0; req.bad = false;
    pbF64(uid, 1, lo); pbF64(uid, 2, hi);
    pbVarField(cfg, 1, 1); pbVarField(cfg, 2, 0);
    if (msgLen) pbBytes(body, 2, msg, msgLen);
    pbBytes(req, 1, uid.b, uid.n); pbF32(req, 2, msgId); pbBytes(req, 3, cfg.b, cfg.n); pbBytes(req, 4, body.b, body.n);
    if (req.bad) return false;
    static uint8_t q[7 + 3 + 2 + sizeof req.b + 4];
    uint32_t o = 7;
    q[o++] = 0x01;
    const uint16_t tl = uint16_t(2 + req.n);
    q[o++] = uint8_t(tl); q[o++] = uint8_t(tl >> 8);
    q[o++] = uint8_t(req.n); q[o++] = uint8_t(req.n >> 8);
    memcpy(q + o, req.b, req.n); o += req.n;
    q[o++] = 0x10; q[o++] = 1; q[o++] = 0; q[o++] = 1;
    const uint16_t txn = uint16_t(gSnsTxn++);
    q[0] = 0; q[1] = uint8_t(txn); q[2] = uint8_t(txn >> 8);
    q[3] = 0x20; q[4] = 0; q[5] = uint8_t(o - 7); q[6] = uint8_t((o - 7) >> 8);
    int rc = qrtrSend(1, gSnsNode, gSnsPort, kSnsClientPort, q, o);
    for (unsigned tries = 0; rc == QcomGlinkAgain && !gInGlinkPoll && tries < 25u; ++tries) {
        glinkService();
        IOSleep(2);
        rc = qrtrSend(1, gSnsNode, gSnsPort, kSnsClientPort, q, o);
    }
    return rc == QcomGlinkOk;
}

void snsSuid(const char *type) {
    Pb m = {};
    pbBytes(m, 1, reinterpret_cast<const uint8_t *>(type), uint32_t(strlen(type)));
    pbVarField(m, 2, 1); pbVarField(m, 3, 1);
    (void)snsSend(kSuid, kSuid, 512, m.b, m.n);
}

void snsAccelEnable(bool on) {
    if (!gAccelFound) return;
    if (!on) {
        if (gAccelOn && snsSend(gAccelLo, gAccelHi, 10, nullptr, 0)) gAccelOn = false;
        return;
    }
    Pb m = {};
    pbF32(m, 1, 0x41200000u);  // 10.0 Hz
    if (snsSend(gAccelLo, gAccelHi, 513, m.b, m.n)) gAccelOn = true;
}

void snsAlsEnable(bool on) {
    if (!gAlsFound) return;
    if (!on) {
        if (gAlsOn && snsSend(gAlsLo, gAlsHi, 10, nullptr, 0)) gAlsOn = false;
        return;
    }
    if (snsSend(gAlsLo, gAlsHi, 514, nullptr, 0)) gAlsOn = true;
}

void snsEvent(const uint8_t *d, uint32_t n) {
    PbIn in = {d, n, 0};
    uint32_t f, w, len; uint64_t v; const uint8_t *ptr;
    uint64_t lo = 0, hi = 0;
    while (pbNext(in, f, w, v, ptr, len)) {
        if (f == 1 && w == 2) {
            PbIn u = {ptr, len, 0}; uint32_t f2, w2, l2; uint64_t v2; const uint8_t *p2;
            while (pbNext(u, f2, w2, v2, p2, l2)) { if (f2 == 1) lo = v2; if (f2 == 2) hi = v2; }
        } else if (f == 2 && w == 2) {
            PbIn r = {ptr, len, 0}; uint32_t f2, w2, l2; uint64_t v2; const uint8_t *p2;
            uint32_t msgId = 0; const uint8_t *msg = nullptr; uint32_t msgLen = 0;
            while (pbNext(r, f2, w2, v2, p2, l2)) {
                if (f2 == 1) msgId = uint32_t(v2);
                if (f2 == 3 && w2 == 2) { msg = p2; msgLen = l2; }
            }
            if (msgId == 768 && msg) {
                PbIn s2 = {msg, msgLen, 0}; uint32_t f3, w3, l3; uint64_t v3; const uint8_t *p3;
                char type[32] = ""; unsigned count = 0; uint64_t flo = 0, fhi = 0;
                while (pbNext(s2, f3, w3, v3, p3, l3)) {
                    if (f3 == 1 && w3 == 2) {
                        const uint32_t k = l3 < sizeof type - 1 ? l3 : sizeof type - 1;
                        memcpy(type, p3, k); type[k] = 0;
                    }
                    if (f3 == 2 && w3 == 2) {
                        PbIn u = {p3, l3, 0}; uint32_t f4, w4, l4; uint64_t v4; const uint8_t *p4;
                        uint64_t a = 0, b = 0;
                        while (pbNext(u, f4, w4, v4, p4, l4)) { if (f4 == 1) a = v4; if (f4 == 2) b = v4; }
                        if (!count) { flo = a; fhi = b; }
                        ++count;
                    }
                }
                if (!strcmp(type, "accel") && count && !gAccelFound) {
                    gAccelFound = true; gAccelLo = flo; gAccelHi = fhi;
                    native_slpi_stats[6] = native_slpi_stats[6] | 1;
                }
                if (!strcmp(type, "ambient_light") && count && !gAlsFound) {
                    gAlsFound = true; gAlsLo = flo; gAlsHi = fhi;
                    native_slpi_stats[6] = native_slpi_stats[6] | 2;
                }
                if (!strcmp(type, "gyro") && count && !gGyroFound) {
                    gGyroFound = true; gGyroLo = flo; gGyroHi = fhi;
                    native_slpi_stats[6] = native_slpi_stats[6] | 4;
                }
            } else if (msgId == 1025 && msg && gAccelFound && lo == gAccelLo && hi == gAccelHi) {
                PbIn s2 = {msg, msgLen, 0}; uint32_t f3, w3, l3; uint64_t v3; const uint8_t *p3;
                unsigned k = 0;
                while (pbNext(s2, f3, w3, v3, p3, l3)) {
                    if (f3 == 1 && w3 == 5 && k < 3) gAccel[k++] = uint32_t(v3);
                    if (f3 == 1 && w3 == 2) {
                        for (uint32_t i = 0; i + 4 <= l3 && k < 3; i += 4) memcpy(&gAccel[k++], p3 + i, 4);
                    }
                }
                native_slpi_stats[8] = milliFromF32(gAccel[0]);
                native_slpi_stats[9] = milliFromF32(gAccel[1]);
                native_slpi_stats[10] = milliFromF32(gAccel[2]);
                native_slpi_stats[7] = native_slpi_stats[7] + 1;
                if (native_slpi_stats[0] >= 30 && native_slpi_stats[0] < 33) setStage(33);
            } else if (msgId == 1025 && msg && gAlsFound && lo == gAlsLo && hi == gAlsHi) {
                PbIn s2 = {msg, msgLen, 0}; uint32_t f3, w3, l3; uint64_t v3; const uint8_t *p3;
                unsigned k = 0;
                gAls[0] = 0; gAls[1] = 0;
                while (pbNext(s2, f3, w3, v3, p3, l3)) {
                    if (f3 == 1 && w3 == 5 && k < 2) gAls[k++] = uint32_t(v3);
                    if (f3 == 1 && w3 == 2) {
                        for (uint32_t i = 0; i + 4 <= l3 && k < 2; i += 4) memcpy(&gAls[k++], p3 + i, 4);
                    }
                }
                native_slpi_stats[11] = milliFromF32(gAls[0]);
                native_slpi_stats[12] = native_slpi_stats[12] + 1;
            }
        }
    }
}

void snsHandle(const uint8_t *q, uint32_t n) {
    if (n < 7) return;
    const uint8_t type = q[0];
    const uint16_t msg = uint16_t(q[3] | (q[4] << 8)), len = uint16_t(q[5] | (q[6] << 8));
    if (7u + len > n) return;
    if (type == 4 && (msg == 0x21 || msg == 0x22)) {
        for (uint32_t at = 7; at + 3 <= 7u + len;) {
            const uint8_t t = q[at];
            const uint16_t l = uint16_t(q[at + 1] | (q[at + 2] << 8));
            if (at + 3 + l > 7u + len) break;
            if (t == 0x02 && l >= 2) {
                const uint16_t pl = uint16_t(q[at + 3] | (q[at + 4] << 8));
                if (2u + pl <= l) snsEvent(q + at + 5, pl);
            }
            at += 3 + l;
        }
    }
}

void ipcrtrState(void *, QcomGlinkChannel *, int) {}

void ipcrtrReceive(void *, QcomGlinkChannel *, const uint8_t *d, uint32_t n) {
    if (n < 32) return;
    uint32_t h[8];
    memcpy(h, d, 32);
    const uint32_t type = h[1];
    if (type == 1) {
        if (h[4] & 1u) {
            uint32_t r[5] = {7, kQrtrNodeApps, h[7], 0, 0};
            if (qrtrSend(7, h[2], kQrtrPortCtrl, kQrtrPortCtrl, reinterpret_cast<const uint8_t *>(r), sizeof r) == QcomGlinkAgain) {
                for (unsigned i = 0; i < 8; ++i) {
                    if (!gPendingResumes[i].valid) {
                        gPendingResumes[i].dstNode = h[2];
                        gPendingResumes[i].dstPort = kQrtrPortCtrl;
                        gPendingResumes[i].srcPort = kQrtrPortCtrl;
                        memcpy(gPendingResumes[i].payload, r, sizeof r);
                        gPendingResumes[i].valid = true;
                        break;
                    }
                }
            }
        }
        const uint32_t pay = h[5] <= n - 32 ? h[5] : n - 32;
        if (h[7] == kPdmPort) { pdmHandle(h[2], h[3], d + 32, pay); return; }
        if (h[7] == kSnsClientPort) { snsHandle(d + 32, pay); return; }
        return;
    }
    uint32_t c[5] = {};
    memcpy(c, d + 32, n - 32 < sizeof c ? n - 32 : sizeof c);
    if (type == 4 && c[0] == 4 && c[1] == kSnsService) {
        gSnsNode = c[3]; gSnsPort = c[4]; gSnsNextMs = 0;
        if (native_slpi_stats[0] >= 30 && native_slpi_stats[0] < 32) setStage(32);
    }
    if (type == 2 && !gHelloSent) {
        qrtrSendHello();
        if (gHelloSent) pdmAnnounce();
    }
}

const QcomGlinkClient kIpcrtrClient = {ipcrtrState, ipcrtrReceive};

// ---- FastRPC apps_std reverse-tunnel (sscrpcd/sdsprpcd role) ----
namespace frpc {
constexpr uint32_t kTgid = 0x2a;
constexpr uint32_t kStdHandle = 0x5a01;
constexpr uint32_t kSeqCap = 0x10000, kReplyCap = 0x20000;

uint32_t gPd = 2, gSidCb = 1;
Win gBuf, gSmmu;
QcomGlinkChannel *gCh;
uint8_t *gChStore;
bool gUp, gRsp, gDone, gSetup;
struct Done { uint64_t ctx; int32_t ret; bool used; } gDoneTab[8];
uint64_t gUpMs, gRspCtx, gCtxSeq = 1, gLastCtx, gLastAt[16];
int32_t gRspRet, gCallTid = int32_t(kTgid);

struct Listener {
    const char *name;
    uint64_t base;
    uint32_t client, pd;
    uint64_t ctx;
    bool armed, registered;
    uint32_t prim[4];
    uint64_t at[4];
    unsigned served;
};
Listener gL[2] = {
    {"root", 0x80000, kTgid + 1, 0, 0, false, false, {}, {}, 0},
    {"sensors", 0x40000, kTgid, 2, 0, false, false, {}, {}, 0},
};
uint8_t *gReply;
uint8_t *gInCopy;
bool gServing;

zizhan_slpi_std::Fs *gFs;
unsigned gSeedFiles;
bool gFsReady;

void *fsAlloc(uint32_t n) { return IOMallocData(n); }
void fsFree(void *p, uint32_t n) { IOFreeData(p, n); }
void fsPrint(const char *) {}

void fsSetup() {
    if (gFsReady) return;
    gFsReady = true;
    gFs = static_cast<zizhan_slpi_std::Fs *>(IOMallocData(sizeof(zizhan_slpi_std::Fs)));
    if (!gFs) { setNote("seed:", "oom"); return; }
    bzero(gFs, sizeof(*gFs));
    gFs->alloc = fsAlloc; gFs->release = fsFree; gFs->print = fsPrint; gFs->ramLimit = 16u << 20;
    bool ok = false;
    if (&native_slpi_sensors_fs && &native_slpi_sensors_fs_size && native_slpi_sensors_fs_size > 8u) {
        const uint32_t n = native_slpi_sensors_fs_size;
        uint8_t *copy = static_cast<uint8_t *>(IOMallocData(n));
        if (copy) {
            memcpy(copy, native_slpi_sensors_fs, n);
            ok = zizhan_slpi_std::mountSeed(*gFs, copy, n, &gSeedFiles);
            if (!ok) IOFreeData(copy, n);
        }
    }
    native_slpi_stats[4] = (int32_t)gSeedFiles;
    if (!ok) setNote("seed:", "missing");
}

void state(void *, QcomGlinkChannel *, int up) {
    gUp = up != 0;
    gUpMs = nowMs();
    if (gUp && native_slpi_stats[0] >= 30 && native_slpi_stats[0] < 31) setStage(31);
}

void receive(void *, QcomGlinkChannel *, const uint8_t *d, uint32_t n) {
    if (n < 12) return;
    memcpy(&gRspCtx, d, 8);
    memcpy(&gRspRet, d + 8, 4);
    gRsp = true;
    for (auto &e : gDoneTab) {
        if (!e.used) { e = {gRspCtx, gRspRet, true}; break; }
    }
}

const QcomGlinkClient kClient = {state, receive};

uint32_t smmuRd(void *ctx, unsigned off) { return rd(*static_cast<Win *>(ctx), off); }
void smmuWr(void *ctx, unsigned off, uint32_t v) { wr(*static_cast<Win *>(ctx), off, v); }

bool smmuSetup(uint16_t sid) {
    AppsSmmuLock lock;
    if (!lock.ready()) { setNote("smmu:", "lock"); return false; }
    if (!gSmmu.va && !mapWin(gSmmu, kAppsSmmu, kAppsSmmuSize)) { setNote("smmu:", "map"); return false; }
    const smmu_io io = {&gSmmu, smmuRd, smmuWr};
    const smmu_plan plan = smmu_plan_bypass(&io, sid, kFrpcBufPa, kFrpcBufSize);
    const char *err = smmu_configure_bypass(&io, &plan, sid);
    if (err) { setNote("smmu:", err); return false; }
    return true;
}

void frpcWr32(uint64_t at, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(gBuf.va + at) = v; }
void put64(uint64_t at, uint64_t v) { *reinterpret_cast<volatile uint64_t *>(gBuf.va + at) = v; }
void frpcZero4(uint64_t at, uint64_t bytes) {
    uint64_t i = 0;
    for (; ((at + i) & 7ull) == 0ull && i + 8ull <= bytes; i += 8ull)
        *reinterpret_cast<volatile uint64_t *>(gBuf.va + at + i) = 0ull;
    for (; i + 4ull <= bytes; i += 4ull)
        *reinterpret_cast<volatile uint32_t *>(gBuf.va + at + i) = 0u;
    for (; i < bytes; ++i) gBuf.va[at + i] = 0u;
}
void frpcCopyTo(uint64_t at, const uint8_t *src, uint32_t len) {
    uint32_t k = 0;
    for (; ((at + k) & 7ull) == 0ull && k + 8u <= len; k += 8u) {
        uint64_t w = 0; memcpy(&w, src + k, 8);
        *reinterpret_cast<volatile uint64_t *>(gBuf.va + at + k) = w;
    }
    for (; ((at + k) & 3ull) == 0ull && k + 4u <= len; k += 4u) {
        uint32_t w = 0; memcpy(&w, src + k, 4);
        *reinterpret_cast<volatile uint32_t *>(gBuf.va + at + k) = w;
    }
    for (; k < len; ++k) gBuf.va[at + k] = src[k];
}
void frpcCopyFrom(uint8_t *dst, uint64_t at, uint32_t len) {
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t k = 0;
    for (; ((at + k) & 7ull) == 0ull && k + 8u <= len; k += 8u) {
        const uint64_t w = *reinterpret_cast<const volatile uint64_t *>(gBuf.va + at + k);
        memcpy(dst + k, &w, 8);
    }
    for (; ((at + k) & 3ull) == 0ull && k + 4u <= len; k += 4u) {
        const uint32_t w = *reinterpret_cast<const volatile uint32_t *>(gBuf.va + at + k);
        memcpy(dst + k, &w, 4);
    }
    for (; k < len; ++k) dst[k] = gBuf.va[at + k];
}

struct Arg { void *p; uint32_t len; };
void serviceListeners();

constexpr uint32_t sc(uint32_t method, uint32_t in, uint32_t out) {
    return (method << 24) | (in << 16) | (out << 8);
}

int invokeAt(uint64_t base, uint32_t clientId, uint32_t handle, uint32_t s, const Arg *in, unsigned nin, Arg *out, unsigned nout, uint32_t timeoutMs) {
    const unsigned n = nin + nout;
    if (n > 16) return -2;
    const uint64_t meta = (16 + 8 + 16) * uint64_t(n) + 8 * 16 + 4 * 64 + 4;
    frpcZero4(base, (meta + 3) & ~3ull);
    uint64_t off = base + ((meta + 127) & ~127ull), at[16] = {};
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t len = i < nin ? in[i].len : out[i - nin].len;
        const uint64_t ra = base + 16ull * i, li = base + 16ull * n + 8ull * i, pg = base + 24ull * n + 16ull * i;
        frpcWr32(li + 4, i);
        if (!len) continue;
        off = (off + 127) & ~127ull;
        if (off + len > kFrpcBufSize) return -3;
        at[i] = off;
        put64(ra, uint64_t(uintptr_t(gBuf.va + off))); put64(ra + 8, len);
        frpcWr32(li, 1);
        const uint64_t first = (kFrpcBufPa + off) & ~0xfffull, last = (kFrpcBufPa + off + len - 1) & ~0xfffull;
        put64(pg, (uint64_t(gSidCb) << 32) | first); put64(pg + 8, last - first + 0x1000);
        if (i < nin && in[i].p) frpcCopyTo(off, static_cast<const uint8_t *>(in[i].p), len);
        off += len;
    }
    for (unsigned i = 0; i < 16; ++i) gLastAt[i] = at[i];
    __asm__ volatile("dsb sy" ::: "memory");
    struct __attribute__((packed)) {
        int32_t client; int32_t tid; uint64_t ctx; uint32_t handle, sc; uint64_t addr, size;
    } msg = {
        int32_t(clientId), gCallTid, (gCtxSeq++ << 8) | gPd, handle, s,
        (uint64_t(gSidCb) << 32) | (kFrpcBufPa + base), (off - base + 0xfff) & ~0xfffull
    };
    gRsp = false;
    gLastCtx = msg.ctx;
    int rc = qcom_glink_send(&gGlink, gCh, &msg, sizeof msg);
    for (uint64_t s0 = nowMs(); rc == QcomGlinkAgain && nowMs() - s0 < 2000;) {
        glinkService();
        IOSleep(2);
        rc = qcom_glink_send(&gGlink, gCh, &msg, sizeof msg);
    }
    if (rc != QcomGlinkOk) return -4;
    if (!timeoutMs) return 0;
    const uint64_t t0 = nowMs();
    auto mine = [&](int32_t *ret) {
        for (auto &e : gDoneTab) {
            if (e.used && e.ctx == msg.ctx) { *ret = e.ret; e.used = false; return true; }
        }
        return false;
    };
    int32_t ret = 0;
    bool got = false;
    while (!(got = mine(&ret)) && nowMs() - t0 < timeoutMs) {
        glinkService();
        serviceListeners();
        IOSleep(1);
    }
    if (!got) return -5;
    for (unsigned i = nin; i < n; ++i) {
        if (!at[i] || !out[i - nin].p) continue;
        frpcCopyFrom(static_cast<uint8_t *>(out[i - nin].p), at[i], out[i - nin].len);
    }
    return ret;
}

int invoke(uint32_t clientId, uint32_t handle, uint32_t s, const Arg *in, unsigned nin, Arg *out, unsigned nout, uint32_t timeoutMs) {
    return invokeAt(0, clientId, handle, s, in, nin, out, nout, timeoutMs);
}

bool takeDone(uint64_t ctx, int32_t *ret) {
    for (auto &e : gDoneTab) {
        if (e.used && e.ctx == ctx) { *ret = e.ret; e.used = false; return true; }
    }
    return false;
}

bool next2(Listener &l, uint32_t rctx, int32_t result, uint32_t replyLen) {
    l.prim[0] = rctx; l.prim[1] = uint32_t(result); l.prim[2] = replyLen; l.prim[3] = kSeqCap;
    uint32_t outPrim[4] = {};
    Arg in[2] = {{l.prim, 16}, {gReply, replyLen}}, out[2] = {{outPrim, 16}, {gReply, kSeqCap}};
    gPd = l.pd;
    gCallTid = int32_t(l.client + 0x100);
    const int r = invokeAt(l.base, l.client, 3, sc(4, 2, 2), in, 2, out, 2, 0);
    gCallTid = int32_t(kTgid);
    l.ctx = gLastCtx; l.armed = r == 0;
    for (unsigned i = 0; i < 4; ++i) l.at[i] = gLastAt[i];
    return l.armed;
}

bool registerDefault(Listener &l) {
    static const char name[] = "adsp_default_listener";
    static uint8_t dlerr[256];
    uint32_t prim[2] = {sizeof name, sizeof dlerr}, outPrim[2] = {0, 0xffffffffu};
    Arg in[2] = {{prim, 8}, {const_cast<char *>(name), sizeof name}}, out[2] = {{outPrim, 8}, {dlerr, sizeof dlerr}};
    gPd = l.pd;
    int r = invoke(l.client, 0, sc(0, 2, 2), in, 2, out, 2, 5000);
    if (r || outPrim[1]) return false;
    gPd = l.pd;
    r = invoke(l.client, outPrim[0], sc(0, 0, 0), nullptr, 0, nullptr, 0, 5000);
    return r == 0;
}

bool attachAndListen(Listener &l) {
    int32_t id = int32_t(l.client);
    Arg a = {&id, 4};
    gPd = l.pd;
    int r = invoke(0, 1, sc(0, 1, 0), &a, 1, nullptr, 0, 3000);
    if (r) return false;
    gPd = l.pd;
    gCallTid = int32_t(l.client + 0x100);
    r = invoke(l.client, 3, sc(3, 0, 0), nullptr, 0, nullptr, 0, 3000);
    gCallTid = int32_t(kTgid);
    if (r || !next2(l, 0, -1, 0)) return false;
    l.registered = registerDefault(l);
    return true;
}

void serve(Listener &l, int32_t ret) {
    uint32_t req[4];
    for (unsigned i = 0; i < 4; ++i) req[i] = rd(gBuf, l.at[2] + 4 * i);
    const uint32_t rctx = req[0], handle = req[1], rsc = req[2], need = req[3];
    const unsigned nin = (rsc >> 16) & 0xff, nout = (rsc >> 8) & 0xff;
    uint32_t method = (rsc >> 24) & 0x1f;
    ++l.served;
    if (ret || need > kSeqCap || nin > 8 || nout > 8 || !gInCopy || !gReply) {
        if (!ret) next2(l, rctx, 0x14, 0);
        return;
    }
    uint8_t *inCopy = gInCopy;
    frpcCopyFrom(inCopy, l.at[3], need);
    const uint8_t *inP[8] = {};
    uint32_t inLen[8] = {}, outLen[8] = {}, pos = 0;
    bool bad = false;
    auto u32at = [&](uint32_t at) {
        uint32_t v = 0;
        if (at + 4 <= need) memcpy(&v, inCopy + at, 4); else bad = true;
        return v;
    };
    for (unsigned i = 0; i < nin; ++i) {
        inLen[i] = u32at(pos); pos += 4;
        if (!inLen[i]) continue;
        pos = (pos + 7) & ~7u;
        if (pos > need || inLen[i] > need - pos) { bad = true; break; }
        inP[i] = inCopy + pos; pos += inLen[i];
    }
    for (unsigned i = 0; i < nout && !bad; ++i) { outLen[i] = u32at(pos); pos += 4; }
    uint8_t *outP[8] = {};
    uint32_t rlen = 0;
    for (unsigned i = 0; i < nout && !bad; ++i) {
        if (rlen + 4 > kReplyCap) { bad = true; break; }
        memcpy(gReply + rlen, &outLen[i], 4); rlen += 4;
        if (!outLen[i]) continue;
        rlen = (rlen + 7) & ~7u;
        if (rlen > kReplyCap || outLen[i] > kReplyCap - rlen) { bad = true; break; }
        outP[i] = gReply + rlen; memset(outP[i], 0, outLen[i]); rlen += outLen[i];
    }
    if (bad) { next2(l, rctx, 0xe, 0); return; }
    auto str = [&](unsigned i) -> const char * {
        if (i >= nin || !inP[i] || !inLen[i] || inP[i][inLen[i] - 1]) return "";
        return reinterpret_cast<const char *>(inP[i]);
    };
    auto put32 = [&](unsigned o, unsigned word, uint32_t v) {
        if (o < nout && outP[o] && outLen[o] >= 4 * word + 4) memcpy(outP[o] + 4 * word, &v, 4);
    };
    int32_t result = 0x14;
    if (handle == 0 && method == 0) {
        const bool std = !strcmp(str(1), "apps_std");
        put32(0, 0, std ? kStdHandle : 0);
        put32(0, 1, std ? 0 : 0x3e);
        result = std ? 0 : 0x3e;
    } else if (handle == 0 && method == 1) {
        result = 0;
    } else if (handle == kStdHandle) {
        if (method == 31 && inP[0] && inLen[0] >= 4) memcpy(&method, inP[0], 4);
        fsSetup();
        if (gFs) {
            const zizhan_slpi_std::Call call{inP, inLen, nin, outP, outLen, nout};
            result = zizhan_slpi_std::invoke(*gFs, method, call);
            native_slpi_stats[3] = (int32_t)gFs->calls;
            native_slpi_stats[5] = (int32_t)gFs->missing;
            if (gFs->missing && gFs->lastMissing[0]) setNote("miss:", gFs->lastMissing);
        }
    }
    next2(l, rctx, result, result ? 0 : rlen);
}

void serviceListeners() {
    if (gServing) return;
    gServing = true;
    for (auto &l : gL) {
        int32_t ret = 0;
        if (l.armed && takeDone(l.ctx, &ret)) { l.armed = false; serve(l, ret); }
    }
    gServing = false;
}

void run() {
    static uint64_t nextTry;
    static unsigned tries;
    static bool rootOk, snsOk;
    if (!gSetup) {
        gSetup = true;
        if (!gReply) gReply = static_cast<uint8_t *>(IOMallocData(kReplyCap));
        if (!gInCopy) gInCopy = static_cast<uint8_t *>(IOMallocData(kSeqCap));
        if (!gReply || !gInCopy) { gDone = true; setNote("frpc:", "oom"); return; }
        bzero(gReply, kReplyCap);
        bzero(gInCopy, kSeqCap);
        const bool s1 = gBuf.va && smmuSetup(0x541);
        const bool s3 = gBuf.va && smmuSetup(0x543);
        if (!s1 && !s3) { gDone = true; return; }
        gSidCb = 1;
        rootOk = attachAndListen(gL[0]);
    }
    const uint64_t now = nowMs();
    if (!snsOk && tries < 40 && now >= nextTry) {
        nextTry = now + 500;
        ++tries;
        gSidCb = 1;
        snsOk = attachAndListen(gL[1]);
        if (snsOk) setNote("frpc:", rootOk ? "root+sns" : "sns");
    }
    serviceListeners();
}
}  // namespace frpc

// ---- GLINK lifecycle ----
void glinkStart() {
    int rc = -103;
    if (sheng_adsp_smem_lock()) {
        rc = qcom_smem_alloc(&gSmem, &gPart, 478, 32);
        if (rc == QcomSmemOk || rc == QcomSmemExists) rc = qcom_smem_alloc(&gSmem, &gPart, 479, 0x4000);
        sheng_adsp_smem_unlock();
    }
    uint32_t dsz = 0, tsz = 0;
    volatile uint8_t *desc = smemItem(478, &dsz), *txf = smemItem(479, &tsz);
    if ((rc != QcomSmemOk && rc != QcomSmemExists) || !desc || !txf) {
        setFail(29, rc);
        return;
    }
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, tsz}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    if (!gIpcrtrStore) gIpcrtrStore = static_cast<uint8_t *>(IOMallocData(4 * 0x4400));
    if (!gIpcrtrStore) { setFail(29, -12); return; }
    bzero(gIpcrtrStore, 4 * 0x4400);
    gIpcrtr = qcom_glink_channel(&gGlink, "IPCRTR", 0x4400, 4, gIpcrtrStore, &kIpcrtrClient, nullptr, 0);
    if (gSlpiMode >= 3) {
        (void)mapWin(frpc::gBuf, kFrpcBufPa, kFrpcBufSize, kIOMapWriteCombineCache);
        if (!frpc::gChStore) frpc::gChStore = static_cast<uint8_t *>(IOMallocData(4 * 0x400));
        if (frpc::gChStore) {
            bzero(frpc::gChStore, 4 * 0x400);
            frpc::gCh = qcom_glink_channel(&gGlink, "fastrpcglink-apps-dsp", 0x400, 4, frpc::gChStore, &frpc::kClient, nullptr, 0);
        }
    }
    gGlinkOn = true;
    setStage(30);
}

void glinkService() {
    if (!gGlinkOn || gInGlinkPoll) return;
    gInGlinkPoll = true;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = smemItem(480, &size)) qcom_glink_set_rx(&gGlink, rx, size);
    }
    qcom_glink_poll(&gGlink);
    flushPendingResumes();
    native_slpi_stats[15] = (int32_t)gGlink.rx_messages;
    gInGlinkPoll = false;
}

// ---- Firmware open/load via AdspFirmware.c ("modem:slpi") ----
struct Image {
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
};
Image gSlpiImage;

int fileRead(void *ctx, uint64_t offset, void *to, size_t length) {
    return sheng_fw_read(ctx, offset, to, length);
}

void releaseImage(Image &img) {
    if (img.file) sheng_fw_close(img.file);
    img.file = nullptr;
}

void slpiThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "slpi");

    // Wait for AdspProbe to finish booting ADSP (shares SMEM mutex, AOSS QMP, and lcx/lmx rails).
    for (unsigned waited = 0; waited < 600 && !sheng_adsp_shared_ready(); ++waited) IOSleep(100);
    if (!sheng_adsp_shared_ready()) { setFail(1, -19); return; }
    setStage(1);

    if (!mapWin(gSmemW, kSmem, kSmemSize) || !mapWin(gIpcc, kIpcc, 0x1000)) { setFail(2, -12); return; }
    gSmem = {gSmemW.va, uint32_t(kSmemSize)};
    setStage(2);

    // Open modem:slpi (AdspFirmware.c mounts modem_a/modem_b FAT32 read-only and joins slpi.mdt + b00..).
    int rc = 0;
    for (unsigned retry = 0; retry < 20; ++retry) {
        rc = sheng_fw_open("modem:slpi", &gSlpiImage.file, &gSlpiImage.size);
        if (!rc) break;
        IOSleep(500);
    }
    if (rc) { setNote("fw:", "modem:slpi"); setFail(5, rc); return; }
    rc = qcom_mdt_parse(&gSlpiImage.mdt, gSlpiImage.size, fileRead, gSlpiImage.file);
    if (rc) { releaseImage(gSlpiImage); setFail(8, rc); return; }
    if (qcom_mdt_span(&gSlpiImage.mdt) > kSlpiSize) { releaseImage(gSlpiImage); setFail(9, -28); return; }
    setStage(9);

    if ((rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemote, &gPart))) {
        releaseImage(gSlpiImage); setFail(10, rc); return;
    }
    if (sheng_adsp_smem_lock()) {
        rc = qcom_smem_alloc(&gSmem, &gPart, kItemOut, QCOM_SMP2P_ITEM_BYTES);
        sheng_adsp_smem_unlock();
    } else {
        rc = -16;
    }
    if (rc != QcomSmemOk && rc != QcomSmemExists) { releaseImage(gSlpiImage); setFail(11, rc); return; }
    uint32_t outSize = 0;
    volatile uint8_t *out = smemItem(kItemOut, &outSize);
    if (!out || outSize < QCOM_SMP2P_ITEM_BYTES) { releaseImage(gSlpiImage); setFail(12, -2); return; }
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(out), 0, kRemote);
    if (qcom_smp2p_add_entry(&gP2p, "master-kernel") < 0) { releaseImage(gSlpiImage); setFail(13, -2); return; }
    ring(kIpccSlpi, QCOM_IPCC_SIGNAL_SMP2P);
    setStage(13);

    if ((rc = sheng_adsp_slpi_load_state(1))) { releaseImage(gSlpiImage); setFail(15, rc); return; }
    setStage(15);

    // Copy MDT metadata into fixed cvp_mem carveout (kMetaBase) and authenticate under PAS lock.
    const uint64_t metaBytes = qcom_mdt_metadata_size(&gSlpiImage.mdt);
    Win metaWin = {};
    if (metaBytes > kMetaSize || !mapWin(metaWin, kMetaBase, kMetaSize, kIOMapInhibitCache)) {
        releaseImage(gSlpiImage); setFail(19, -12); return;
    }
    uint8_t *staging = static_cast<uint8_t *>(IOMallocData((vm_size_t)kMetaSize));
    const bool metaOk = staging && !(rc = qcom_mdt_metadata(&gSlpiImage.mdt, fileRead, gSlpiImage.file, staging, metaBytes));
    if (metaOk) {
        for (uint64_t i = 0; i < metaBytes; i += 4) {
            uint32_t w = 0;
            memcpy(&w, staging + i, metaBytes - i < 4 ? size_t(metaBytes - i) : 4);
            wr(metaWin, i, w);
        }
    }
    if (staging) IOFreeData(staging, (vm_size_t)kMetaSize);
    unmapWin(metaWin);
    if (!metaOk) { releaseImage(gSlpiImage); setFail(20, rc ? rc : -12); return; }
    setStage(20);

    native_liuqin_pas_lock();
    (void)scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0);
    if (!scmOk(scm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), kPas, kMetaBase, 0))) {
        native_liuqin_pas_unlock(); releaseImage(gSlpiImage); setFail(21, -1); return;
    }
    if (gSlpiImage.mdt.relocatable &&
        !scmOk(scm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), kPas, kSlpiBase, qcom_mdt_span(&gSlpiImage.mdt)))) {
        native_liuqin_pas_unlock(); releaseImage(gSlpiImage); setFail(22, -2); return;
    }

    Win region = {};
    constexpr size_t kChunk = 256 * 1024;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    if (!bounce || !mapWin(region, kSlpiBase, kSlpiSize, kIOMapWriteCombineCache)) {
        if (bounce) IOFreeData(bounce, kChunk);
        native_liuqin_pas_unlock(); releaseImage(gSlpiImage); setFail(23, -12); return;
    }
    rc = 0;
    for (unsigned i = 0; !rc && i < gSlpiImage.mdt.count; ++i) {
        const QcomMdtSegment &s = gSlpiImage.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&gSlpiImage.mdt, i, kSlpiBase, kSlpiSize, &at)) { rc = -7; break; }
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? size_t(s.file_size - done) : kChunk;
            if (sheng_fw_read(gSlpiImage.file, s.file_offset + done, bounce, n)) { rc = -5; break; }
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) bzero(to + s.file_size, size_t(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    IOFreeData(bounce, kChunk);
    unmapWin(region);
    releaseImage(gSlpiImage);
    if (rc) {
        (void)scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0);
        native_liuqin_pas_unlock(); setFail(25, rc); return;
    }
    setStage(25);

    if (!scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0))) {
        (void)scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0);
        native_liuqin_pas_unlock(); setFail(26, -3); return;
    }
    native_liuqin_pas_unlock();
    setStage(26);

    // Main service loop: SMP2P ready -> GLINK -> FastRPC apps_std -> SSC accel + ALS.
    uint32_t bits = 0, lastBits = 0xffffffffu;
    for (;;) {
        if (slaveBits(&bits) && bits != lastBits) {
            lastBits = bits;
            native_slpi_stats[2] = (int32_t)bits;
            if (bits & kFatal) { readCrash(); setFail(27, -5); break; }
            if ((bits & kReady) && !gGlinkOn) glinkStart();
        }
        if (gGlinkOn) {
            for (unsigned burst = 0; burst < 64; ++burst) {
                const uint32_t rx0 = gGlink.rx_messages;
                const uint32_t calls0 = frpc::gFs ? frpc::gFs->calls : 0u;
                glinkService();
                if (gSlpiMode >= 3 && frpc::gUp && !frpc::gDone) frpc::run();
                if (gAccelOn) break;
                if (gGlink.rx_messages == rx0 && (frpc::gFs ? frpc::gFs->calls : 0u) == calls0) {
                    IODelay(80);
                    glinkService();
                    if (gSlpiMode >= 3 && frpc::gUp && !frpc::gDone) frpc::run();
                    if (gGlink.rx_messages == rx0 && (frpc::gFs ? frpc::gFs->calls : 0u) == calls0) break;
                }
            }
        }
        const uint64_t now = nowMs();
        if (gSlpiMode >= 2 && gSnsNode != 0xffffffffu && gIpcrtr && gIpcrtr->up && now >= gSnsNextMs) {
            switch (gSnsStage) {
            case 0: gSnsNextMs = now + 150; ++gSnsStage; break;
            case 1: snsSuid("registry"); gSnsNextMs = now + 120; ++gSnsStage; break;
            case 2: snsSuid("accel"); gSnsNextMs = now + 120; ++gSnsStage; break;
            case 3: snsSuid("ambient_light"); gSnsNextMs = now + 120; ++gSnsStage; break;
            case 4: snsSuid("gyro"); gSnsNextMs = now + 300; ++gSnsStage; break;
            case 5:
                if (gAccelFound && !gAccelOn) snsAccelEnable(true);
                if (gAlsFound && !gAlsOn) snsAlsEnable(true);
                gSnsNextMs = now + 1000;
                if (gAccelOn) ++gSnsStage;
                break;
            default:
                if (gAccelFound && !gAccelOn) snsAccelEnable(true);
                if (gAlsFound && !gAlsOn) snsAlsEnable(true);
                gSnsNextMs = now + 5000;
                break;
            }
        }
        IOSleep(gAccelOn ? 25 : 2);
    }
}

}  // namespace

extern "C" void sheng_slpi_probe(void) {
    unsigned mode = 4;  // default on in fix/screen-rotation-slpi; slpi=0 disables
    (void)PE_parse_boot_argn("slpi", &mode, sizeof mode);
    if (!mode || native_slpi_stats[0]) return;
    gSlpiMode = mode;
    thread_t thread = nullptr;
    if (kernel_thread_start(slpiThread, nullptr, &thread) != KERN_SUCCESS) {
        setFail(1, -7);
        return;
    }
    thread_deallocate(thread);
}
