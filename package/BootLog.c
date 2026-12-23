// SPDX-License-Identifier: MIT
// Persistent UFS diagnostic log writer for Xiaomi Pad 6 Pro (liuqin, SM8475).
// Enabled with boot-arg log=1: every 2 s writes structured GPU/Metal/Display/HW
// slots and the streaming XNU kernel message buffer (msgbufp) to the bounded
// 32 MiB log window at the end of userdata (NativeUfs native_ufs_log_*), using
// the exact SHLOG001 v5 binary format decoded by scripts/read-liuqin-log.py.
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <kern/misc_protos.h>
#include <IOKit/IOLib.h>
#include <string.h>
#include <stdint.h>
#include "ShengAudioAbi.h"

/* ArmCpu strong hooks required for static arm64e kernel linking (zero DYLD_CHAINED_IMPORT). */
void (*arm64_platform_sleep_hook)(int boot_cpu) = 0;
__attribute__((weak, visibility("hidden"))) void *sheng_pmu_fixup = 0;
__attribute__((weak, visibility("hidden"))) int unixnu_armcpu_spi_mask_refuse(unsigned int irq, int refuse)
{
    (void)irq;
    (void)refuse;
    return -536870201; /* kIOReturnUnsupported: UFS stays in polling mode */
}

/* NativeUfs bounded log window exports (strongly defined in NativeUfs.cpp). */
extern int native_ufs_log_open(uint64_t *, uint64_t *, const char **);
extern int native_ufs_log_write(uint64_t, uint32_t, const void *);
extern int native_ufs_log_sync(void);
extern int native_ufs_log_panic(void);
extern unsigned native_ufs_store_gpt_check(void);

/* XNU kernel message buffer (bsd/sys/msgbuf.h leading fields). */
struct boot_log_msgbuf {
    int msg_magic, msg_size, msg_bufx, msg_bufr;
    char *msg_bufc;
};
extern struct boot_log_msgbuf *msgbufp;

/* Optional board/GPU/display telemetry (build-sheng-source-storage.py generates
 * hidden weak zero defaults in BootLogDefaults.c for every weak_import below). */
struct boot_log_metal_diag {uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps; char opener[3][17]; char reader[3][17]; char name_reader[17]; char starter[3][17]; char report[64]; char report2[64];};
extern struct boot_log_metal_diag native_adreno_metal_diag __attribute__((weak_import));
extern volatile uint32_t native_liuqin_gpu_stats[8] __attribute__((weak_import));
extern char native_liuqin_gpu_phase[64] __attribute__((weak_import));
extern char native_liuqin_gpu_log[2048] __attribute__((weak_import));
extern uint32_t native_adreno_publish_stats(uint32_t *) __attribute__((weak_import));
extern volatile uint32_t native_adreno_mount_fail[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_cp_aperture[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_table_switches[8] __attribute__((weak_import));
extern volatile uint32_t native_legacy_stage __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_accepted_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_rejected_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_reason __attribute__((weak_import));
extern volatile uint32_t native_legacy_gpu_fallbacks __attribute__((weak_import));
extern volatile uint32_t native_legacy_gpu_last_status __attribute__((weak_import));
extern volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_n __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_last __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_max __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_check[8] __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_smmu[24] __attribute__((weak_import));
extern volatile uint32_t native_dpu_stats[20] __attribute__((weak_import));
extern volatile uint32_t native_dpu_pipes[54] __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_running __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_sent __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_interrupts __attribute__((weak_import));
extern volatile uint32_t armcpu_gic_boot[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_core_sgi[8] __attribute__((weak_import));
extern char native_cpufreq_row[120] __attribute__((weak_import));
extern volatile uint32_t native_touch_stage_done __attribute__((weak_import));
extern volatile uint32_t native_touch_frames __attribute__((weak_import));
extern volatile uint32_t native_touch_diag[8] __attribute__((weak_import));
extern volatile int32_t native_buttons_stats[10] __attribute__((weak_import));
extern char native_sleep_obs_row[256] __attribute__((weak_import));
extern char native_sleep_obs_pins[256] __attribute__((weak_import));
extern volatile uint32_t native_sleep_board_stats[10] __attribute__((weak_import));
struct boot_armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};
extern volatile struct boot_armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));
extern volatile int32_t armcpu_sleep_last_cpu_off_rc __attribute__((weak_import));
extern volatile int32_t native_backlight_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_usb_stats[54] __attribute__((weak_import));
extern volatile int32_t native_adsp_stats[16] __attribute__((weak_import));
extern volatile int32_t native_slpi_stats[16] __attribute__((weak_import));
extern char native_slpi_text[96] __attribute__((weak_import));
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern volatile int32_t native_battery_raw[10] __attribute__((weak_import));
extern volatile uint32_t native_board_clock[16] __attribute__((weak_import));
extern volatile int32_t native_audio_stats[16] __attribute__((weak_import));
extern volatile int32_t native_audio_tdm[5] __attribute__((weak_import));
extern volatile int32_t native_audio_trim[17] __attribute__((weak_import));
extern volatile uint32_t native_audio_amps[4][4] __attribute__((weak_import));
extern volatile int32_t native_audio_service[8] __attribute__((weak_import));
extern volatile int32_t native_mic_stats[16] __attribute__((weak_import));
extern volatile int32_t native_mic_capture[8] __attribute__((weak_import));
extern volatile uint32_t native_mic_regs[16] __attribute__((weak_import));
extern volatile int32_t native_audio_sync[5] __attribute__((weak_import));
extern volatile int32_t native_audio_passed __attribute__((weak_import));
extern volatile uint64_t native_audio_pa __attribute__((weak_import));
extern volatile uint64_t native_audio_clock[4] __attribute__((weak_import));
extern const ShengAudioDiag *sheng_audio_diag(void) __attribute__((weak_import));
extern char native_iokit_busy_text[4][192] __attribute__((weak_import));
extern volatile int32_t native_wifi_stats[16] __attribute__((weak_import));
extern char native_liuqin_wifi_log[2048] __attribute__((weak_import));
extern volatile uint64_t native_bluetooth_stats[32] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_boot_state[12] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_processes[4] __attribute__((weak_import));
extern volatile uint64_t native_bluetooth_ibs[8] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_discovery[18] __attribute__((weak_import));
extern size_t sheng_bluetooth_hci_dump(char *, size_t, uint64_t *) __attribute__((weak_import));

/* SHLOG001 v5 on-disk layout (matches UniXNU-sheng/scripts/read-sheng-log.py). */
enum {
    LogBlock = 4096,
    LogMsgFirst = 1,
    LogMsgBlocks = 32,
    LogSlotFirst = 33,
    LogSlotBlocks = 16,
    LogPeriodMs = 2000,
    LogMaxErrors = 3,
};

struct boot_log_header {
    char magic[8];                 /* "SHLOG001" */
    uint32_t version, header_bytes;
    uint64_t boot_id;              /* CNTPCT when the writer started */
    uint64_t first_lba;            /* absolute 4096-byte LBA on LUN 0 */
    uint32_t window_blocks, msg_first, msg_blocks, msg_bytes;
    uint32_t slot_first, slot_blocks, slot_count, slots_written;
    uint32_t uptime_s, rounds, write_errors, gpt_open, gpt_last, state;
    char tag[32];
    uint32_t export_first, export_blocks, export_bytes, export_generation;
    uint32_t export_below;
    uint32_t diag_first, diag_bytes;
    uint32_t msg_mode, msg_resyncs, msg_head_lo, msg_head_hi;
};
_Static_assert(__builtin_offsetof(struct boot_log_header, msg_head_hi) == 160, "SHLOG001 v5 msg_head_hi offset mismatch");
_Static_assert(sizeof(struct boot_log_header) == 168, "SHLOG001 v5 header size mismatch");

/* Writer state observed by SourceStorage.cpp boot_log_check:
 * 0 off, 1 waiting, 2 writing, 3 stopped after errors, 4 stopped (GPT changed), 5 panic flushed. */
volatile unsigned int boot_log_state, boot_log_rounds, boot_log_errors;
const char *volatile boot_log_open_refusal = "";
volatile uint64_t boot_log_first_lba;

static int boot_log_started;
static volatile int boot_log_panicked;
static uint8_t *boot_log_buffer;
static uint8_t *boot_log_panic_buffer;
static uint8_t *boot_log_msg_ring;
static struct boot_log_header *volatile boot_log_live;

static struct {
    const char *bufc;
    int size, bufx, synced;
    uint64_t head, written;
} msg_stream;

static uint64_t log_ticks(void)
{
    uint64_t t = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t));
    return t;
}

static size_t put_line(char *out, size_t at, size_t cap, const char *line)
{
    if (!line || !*line || at + 2 >= cap) return at;
    size_t len = strlen(line);
    if (at + len + 2 > cap) len = cap - at - 2;
    memcpy(out + at, line, len);
    at += len;
    out[at++] = '\n';
    out[at] = '\0';
    return at;
}

static uint32_t copy_msgbuf(uint8_t *out)
{
    memset(out, 0, LogMsgBlocks * LogBlock);
    struct boot_log_msgbuf *m = msgbufp;
    if (!m || !m->msg_bufc || m->msg_size <= 0) return 0;
    int size = m->msg_size, x = m->msg_bufx;
    if (x < 0 || x >= size) x = 0;
    uint32_t n = 0;
    int i = size > (int)(LogMsgBlocks * LogBlock) ? size - (int)(LogMsgBlocks * LogBlock) : 0;
    for (; i < size && n < LogMsgBlocks * LogBlock; ++i) {
        char c = m->msg_bufc[(x + i) % size];
        if (c) out[n++] = (uint8_t)c;
    }
    return n;
}

static void msg_append(uint8_t c)
{
    if (!c) return;
    const uint64_t cap = (uint64_t)LogMsgBlocks * LogBlock;
    boot_log_msg_ring[msg_stream.head % cap] = c;
    ++msg_stream.head;
}

static void msg_stream_round(uint32_t *resyncs)
{
    struct boot_log_msgbuf *m = msgbufp;
    if (!m || !m->msg_bufc || m->msg_size <= 0) return;
    const int size = m->msg_size;
    int x = m->msg_bufx;
    if (x < 0 || x >= size) x = 0;
    if (!msg_stream.synced || msg_stream.bufc != m->msg_bufc || msg_stream.size != size) {
        if (msg_stream.synced) ++*resyncs;
        const int window = (int)(LogMsgBlocks * LogBlock);
        for (int i = size > window ? size - window : 0; i < size; ++i)
            msg_append((uint8_t)m->msg_bufc[(x + i) % size]);
        msg_stream.bufc = m->msg_bufc;
        msg_stream.size = size;
        msg_stream.synced = 1;
    } else {
        for (int i = msg_stream.bufx; i != x; i = (i + 1 == size) ? 0 : i + 1)
            msg_append((uint8_t)m->msg_bufc[i]);
    }
    msg_stream.bufx = x;
}

static int msg_stream_write(void)
{
    if (msg_stream.written == msg_stream.head) return 1;
    uint64_t first = msg_stream.written / LogBlock;
    uint64_t end = (msg_stream.head + LogBlock - 1) / LogBlock;
    if (end - first > LogMsgBlocks) first = end - LogMsgBlocks;
    int ok = 1;
    while (ok && first < end) {
        const uint32_t at = (uint32_t)(first % LogMsgBlocks);
        uint32_t n = (uint32_t)(end - first);
        if (n > LogMsgBlocks - at) n = LogMsgBlocks - at;
        ok = native_ufs_log_write(LogMsgFirst + at, n, boot_log_msg_ring + (uint64_t)at * LogBlock);
        first += n;
    }
    if (ok) msg_stream.written = msg_stream.head;
    return ok;
}

static size_t compose_slot(char *out, size_t cap, uint32_t slot, unsigned now, const char *tag, uint64_t freq)
{
    size_t at = 0;
    char row[320];
    snprintf(row, sizeof row, "liuqin slot=%u t=%us rounds=%u errors=%u tag=%s",
             slot, now, boot_log_rounds, boot_log_errors, tag ? tag : "");
    at = put_line(out, at, cap, row);

    if (&native_liuqin_gpu_stats && &native_liuqin_gpu_phase) {
        snprintf(row, sizeof row, "[gpu] st=%u rc=%u mhz=%u gmu=0x%x/0x%x mtl=%u/0x%x/%u phase=%.60s",
                 native_liuqin_gpu_stats[0], native_liuqin_gpu_stats[1], native_liuqin_gpu_stats[4],
                 native_liuqin_gpu_stats[2], native_liuqin_gpu_stats[3],
                 native_liuqin_gpu_stats[5], native_liuqin_gpu_stats[6], native_liuqin_gpu_stats[7],
                 native_liuqin_gpu_phase);
        at = put_line(out, at, cap, row);
    }

    if (&native_adreno_publish_stats && &native_adreno_cp_aperture && &native_adreno_table_switches && &native_adreno_mount_fail) {
        uint32_t closed = 0;
        const uint32_t opened = native_adreno_publish_stats(&closed);
        snprintf(row, sizeof row,
                 "[metal] pub=%u/%u ap=0x%x/0x%x/0x%x/m%u sw=cp:%u/cpu:%u/cr:%u/ds:%u/live:%u/pk:%u/e:0x%x/s:%u mnt=%u/0x%x/q:%u/n:%u",
                 opened, closed,
                 native_adreno_cp_aperture[0], native_adreno_cp_aperture[1],
                 native_adreno_cp_aperture[2], native_adreno_cp_aperture[3],
                 native_adreno_table_switches[0], native_adreno_table_switches[1],
                 native_adreno_table_switches[2], native_adreno_table_switches[3],
                 native_adreno_table_switches[4], native_adreno_table_switches[5],
                 native_adreno_table_switches[6], native_adreno_table_switches[7],
                 native_adreno_mount_fail[0], native_adreno_mount_fail[1],
                 native_adreno_mount_fail[2], native_adreno_mount_fail[3]);
        at = put_line(out, at, cap, row);
    }

    if (&native_adreno_metal_diag) {
        const struct boot_log_metal_diag *d = &native_adreno_metal_diag;
        snprintf(row, sizeof row,
                 "[metal diag] opens=%u busy=%u bad=%u closes=%u rpt=%u prop=%u name=%u calls=%u sel=%u st=0x%x mb=%u/%u marks=%u infl=%u",
                 d->opens, d->busy, d->bad, d->closes, d->reports, d->property_reads, d->name_reads,
                 d->calls, d->last_selector, d->last_status, d->mb_maps, d->mb_calls, d->marks_total, d->inflight);
        at = put_line(out, at, cap, row);
        snprintf(row, sizeof row,
                 "[metal who] open=%.16s,%.16s start=%.16s,%.16s rpt=%.63s | rpt2=%.63s",
                 d->opener[0], d->opener[1], d->starter[0], d->starter[1], d->report, d->report2);
        at = put_line(out, at, cap, row);
    }

    if (&native_legacy_stage) {
        const uint64_t copy_last_us = (&native_legacy_copy_last && freq) ? (native_legacy_copy_last * 1000000ULL / freq) : 0;
        const uint64_t copy_max_us = (&native_legacy_copy_max && freq) ? (native_legacy_copy_max * 1000000ULL / freq) : 0;
        snprintf(row, sizeof row,
                 "[display] st=%u ok=%u rej=%u/%u gpu_fb=%u/0x%x copy=%llu last=%lluus max=%lluus fmt=%u/%u/%u/no=%u:%08x dir=%u gpu=%u/%u cpu=%u/%u",
                 native_legacy_stage,
                 &native_legacy_swap_accepted_count ? native_legacy_swap_accepted_count : 0u,
                 &native_legacy_swap_rejected_count ? native_legacy_swap_rejected_count : 0u,
                 &native_legacy_rej_reason ? native_legacy_rej_reason : 0u,
                 &native_legacy_gpu_fallbacks ? native_legacy_gpu_fallbacks : 0u,
                 &native_legacy_gpu_last_status ? native_legacy_gpu_last_status : 0u,
                 (unsigned long long)(&native_legacy_copy_n ? native_legacy_copy_n : 0ULL),
                 (unsigned long long)copy_last_us, (unsigned long long)copy_max_us,
                 &native_legacy_formats ? native_legacy_formats[0] : 0u,
                 &native_legacy_formats ? native_legacy_formats[1] : 0u,
                 &native_legacy_formats ? native_legacy_formats[2] : 0u,
                 &native_legacy_formats ? native_legacy_formats[3] : 0u,
                 &native_legacy_formats ? native_legacy_formats[4] : 0u,
                 &native_legacy_formats ? native_legacy_formats[5] : 0u,
                 &native_legacy_formats ? native_legacy_formats[6] : 0u,
                 &native_legacy_formats ? native_legacy_formats[7] : 0u,
                 &native_legacy_formats ? native_legacy_formats[8] : 0u,
                 &native_legacy_formats ? native_legacy_formats[9] : 0u);
        at = put_line(out, at, cap, row);
    }

    if (&native_ufs_dpu_state && &native_legacy_direct) {
        snprintf(row, sizeof row,
                 "[dpu] smmu=0x%x chk=0x%x/0x%x/0x%x/0x%x flips=%u map=%u fail=%u slow=%u max=%uus fb=%u boot=%u wait=%u/%u/%u",
                 native_ufs_dpu_state,
                 &native_ufs_dpu_check ? native_ufs_dpu_check[0] : 0u,
                 &native_ufs_dpu_check ? native_ufs_dpu_check[1] : 0u,
                 &native_ufs_dpu_check ? native_ufs_dpu_check[2] : 0u,
                 &native_ufs_dpu_check ? native_ufs_dpu_check[3] : 0u,
                 native_legacy_direct[0], native_legacy_direct[1], native_legacy_direct[2],
                 native_legacy_direct[3], native_legacy_direct[4], native_legacy_direct[7],
                 native_legacy_direct[8], native_legacy_direct[9], native_legacy_direct[12],
                 native_legacy_direct[13]);
        at = put_line(out, at, cap, row);
    }

    snprintf(row, sizeof row,
             "[hw] smp=%u touch=%u/%u btn=%d/%d/%d/%d bl=%d/%d/req=%d/wr=%d/err=%d cpu=%.64s",
             &armcpu_smp_running ? armcpu_smp_running : 0u,
             &native_touch_stage_done ? native_touch_stage_done : 0u,
             &native_touch_frames ? native_touch_frames : 0u,
             &native_buttons_stats ? native_buttons_stats[0] : 0,
             &native_buttons_stats ? native_buttons_stats[4] : 0,
             &native_buttons_stats ? native_buttons_stats[5] : 0,
             &native_buttons_stats ? native_buttons_stats[8] : 0,
             &native_backlight_stats ? native_backlight_stats[0] : 0,
             &native_backlight_stats ? native_backlight_stats[3] : 0,
             &native_backlight_stats ? native_backlight_stats[1] : 0,
             &native_backlight_stats ? native_backlight_stats[2] : 0,
             &native_backlight_stats ? native_backlight_stats[9] : 0,
             &native_cpufreq_row ? native_cpufreq_row : "");
    at = put_line(out, at, cap, row);

    if (&native_sleep_obs_row && native_sleep_obs_row[0]) {
        snprintf(row, sizeof row, "[sleep-obs] %.220s", native_sleep_obs_row);
        at = put_line(out, at, cap, row);
        if (&native_sleep_obs_pins && native_sleep_obs_pins[0]) {
            snprintf(row, sizeof row, "[sleep-obs pins] %.220s", native_sleep_obs_pins);
            at = put_line(out, at, cap, row);
        }
    }
    if ((&native_sleep_board_stats && native_sleep_board_stats[0]) ||
        (&armcpu_sleep_stats && (armcpu_sleep_stats.phase || armcpu_sleep_stats.entries))) {
        const uint64_t ms = (&armcpu_sleep_stats && freq) ? (armcpu_sleep_stats.asleep_ticks * 1000ULL / freq) : 0ULL;
        snprintf(row, sizeof row,
                 "[sleep] reg=0x%x ph=%u ent=%u rsn=%u intid=%u off_fail=%u off_rc=%d ms=%llu prep=%u/%u pwr=%u rej=%u/%u",
                 &native_sleep_board_stats ? native_sleep_board_stats[0] : 0u,
                 &armcpu_sleep_stats ? armcpu_sleep_stats.phase : 0u,
                 &armcpu_sleep_stats ? armcpu_sleep_stats.entries : 0u,
                 &armcpu_sleep_stats ? armcpu_sleep_stats.last_reason : 0u,
                 &armcpu_sleep_stats ? armcpu_sleep_stats.last_intid : 0u,
                 &armcpu_sleep_stats ? armcpu_sleep_stats.cpu_off_failures : 0u,
                 &armcpu_sleep_last_cpu_off_rc ? armcpu_sleep_last_cpu_off_rc : 0,
                 (unsigned long long)ms,
                 &native_sleep_board_stats ? native_sleep_board_stats[1] : 0u,
                 &native_sleep_board_stats ? native_sleep_board_stats[2] : 0u,
                 &native_sleep_board_stats ? native_sleep_board_stats[3] : 0u,
                 &native_sleep_board_stats ? native_sleep_board_stats[4] : 0u,
                 &native_sleep_board_stats ? native_sleep_board_stats[5] : 0u);
        at = put_line(out, at, cap, row);
    }

    snprintf(row, sizeof row,
             "[io] usb=%d/id=0x%x/smmu=0x%x/rep=0x%x/pwr=%u adsp=%d/err=%d/fw=%d/ch=0x%x bat=%d/%d%%/mv=%d/ma=%d rtc=0x%x/%u",
             &native_usb_stats ? (int32_t)native_usb_stats[0] : 0,
             &native_usb_stats ? native_usb_stats[1] : 0u,
             &native_usb_stats ? native_usb_stats[7] : 0u,
             &native_usb_stats ? native_usb_stats[8] : 0u,
             &native_usb_stats ? native_usb_stats[12] : 0u,
             &native_adsp_stats ? native_adsp_stats[0] : 0,
             &native_adsp_stats ? native_adsp_stats[1] : 0,
             &native_adsp_stats ? native_adsp_stats[7] : 0,
             &native_adsp_stats ? native_adsp_stats[11] : 0,
             &native_battery_stats ? native_battery_stats[0] : 0,
             &native_battery_stats ? native_battery_stats[1] : 0,
             &native_battery_stats ? native_battery_stats[2] : 0,
             &native_battery_stats ? native_battery_stats[3] : 0,
             &native_board_clock ? native_board_clock[0] : 0u,
             &native_board_clock ? native_board_clock[7] : 0u);
    at = put_line(out, at, cap, row);

    if (&native_slpi_stats && native_slpi_stats[0]) {
        snprintf(row, sizeof row,
                 "[slpi] st=%d err=%d bits=0x%x frpc=%d/%d/%d sns=0x%x acc=%d(%d,%d,%d) als=%d(%d) rx=%d scm=%d/%d %s",
                 native_slpi_stats[0], native_slpi_stats[1], native_slpi_stats[2],
                 native_slpi_stats[3], native_slpi_stats[4], native_slpi_stats[5],
                 native_slpi_stats[6], native_slpi_stats[7],
                 native_slpi_stats[8], native_slpi_stats[9], native_slpi_stats[10],
                 native_slpi_stats[12], native_slpi_stats[11], native_slpi_stats[15],
                 native_slpi_stats[13], native_slpi_stats[14],
                 (&native_slpi_text && native_slpi_text[0]) ? native_slpi_text : "");
        at = put_line(out, at, cap, row);
    }

    if (&native_dpu_stats && native_dpu_stats[0]) {
        const uint32_t frames = native_dpu_stats[6] - native_dpu_stats[5];
        const uint32_t us = native_dpu_stats[18], period = native_dpu_stats[19];
        const uint32_t hz = us ? (uint32_t)((uint64_t)frames * 1000000ULL / us) : 0;
        const uint32_t phz = period ? (1000000u / period) : 0;
        snprintf(row, sizeof row,
                 "[dpu hw] st=%u ver=0x%x frames=%u/%uus(%uHz) per=%uus(%uHz) vig0=%x/%x/%x vig1=%x/%x/%x ctl0=%x/%x/%x",
                 native_dpu_stats[0], native_dpu_stats[1], frames, us, hz, period, phz,
                 &native_dpu_pipes ? native_dpu_pipes[0] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[1] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[2] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[4] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[5] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[6] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[42] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[43] : 0u,
                 &native_dpu_pipes ? native_dpu_pipes[44] : 0u);
        at = put_line(out, at, cap, row);
    }

    if (&native_ufs_dpu_smmu && native_ufs_dpu_smmu[0]) {
        const volatile uint32_t *u = native_ufs_dpu_smmu;
        snprintf(row, sizeof row,
                 "[dpu smmu] hdr=0x%x scr0=0x%x id0=0x%x id1=0x%x s0=0x%x/%x/%x/cb=%x/sc=%x s2=0x%x/%x/%x",
                 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[9], u[13], u[14], u[15]);
        at = put_line(out, at, cap, row);
    }

    snprintf(row, sizeof row,
             "[cpu] %.119s | ipi=%llu/%llu typer=0x%x sgi=%u,%u,%u,%u,%u,%u,%u,%u",
             &native_cpufreq_row ? native_cpufreq_row : "",
             (unsigned long long)(&armcpu_ipi_sent ? armcpu_ipi_sent : 0ULL),
             (unsigned long long)(&armcpu_ipi_interrupts ? armcpu_ipi_interrupts : 0ULL),
             &armcpu_gic_boot ? armcpu_gic_boot[3] : 0u,
             &armcpu_core_sgi ? armcpu_core_sgi[0] : 0u, &armcpu_core_sgi ? armcpu_core_sgi[1] : 0u,
             &armcpu_core_sgi ? armcpu_core_sgi[2] : 0u, &armcpu_core_sgi ? armcpu_core_sgi[3] : 0u,
             &armcpu_core_sgi ? armcpu_core_sgi[4] : 0u, &armcpu_core_sgi ? armcpu_core_sgi[5] : 0u,
             &armcpu_core_sgi ? armcpu_core_sgi[6] : 0u, &armcpu_core_sgi ? armcpu_core_sgi[7] : 0u);
    at = put_line(out, at, cap, row);

    if (&native_battery_raw && native_battery_raw[7]) {
        snprintf(row, sizeof row,
                 "[bat raw] cap=%d g1=%d/%d g2=%d/%d temp=%d ua=%d valid=0x%x",
                 native_battery_raw[0], native_battery_raw[1], native_battery_raw[2],
                 native_battery_raw[3], native_battery_raw[4], native_battery_raw[5],
                 native_battery_raw[6], (uint32_t)native_battery_raw[7]);
        at = put_line(out, at, cap, row);
    }

    if (&native_audio_stats && native_audio_stats[0]) {
        snprintf(row, sizeof row,
                 "[audio] st=%d dsp=%d ans=%d h=%x tx=%d/%d amps=0x%x/lock=0x%x/err=0x%x smmu=0x%x bus=%x/%x op=%x i2cerr=%d io=%d/%d ms=%d pa=%llx",
                 native_audio_stats[0], native_audio_stats[1], native_audio_stats[2],
                 (uint32_t)native_audio_stats[3], native_audio_stats[4], native_audio_stats[5],
                 (uint32_t)native_audio_stats[6], (uint32_t)native_audio_stats[7], (uint32_t)native_audio_stats[8],
                 (uint32_t)native_audio_stats[9], (uint32_t)native_audio_stats[10], (uint32_t)native_audio_stats[11],
                 (uint32_t)native_audio_stats[12], native_audio_stats[13],
                 native_audio_stats[14] & 0xffff, (native_audio_stats[14] >> 16) & 0xffff,
                 native_audio_stats[15],
                 (unsigned long long)(&native_audio_pa ? native_audio_pa : 0ULL));
        at = put_line(out, at, cap, row);
        if (&native_audio_trim && native_audio_trim[0]) {
            for (unsigned amp = 0; amp < 4; ++amp) {
                const volatile int32_t *s = &native_audio_trim[1+amp*4];
                snprintf(row, sizeof row, "[audio trim %u] rc=%d map=%x fields=%d different=%d", amp, s[0], (uint32_t)s[1], s[2], s[3]);
                at = put_line(out, at, cap, row);
            }
        }
        if (&native_audio_tdm && native_audio_tdm[0]) {
            snprintf(row, sizeof row, "[audio tdm] open=%d cfg=%d close=%d token=%u",
                     native_audio_tdm[1], native_audio_tdm[2], native_audio_tdm[3], (uint32_t)native_audio_tdm[4]);
            at = put_line(out, at, cap, row);
        }
        if (&native_audio_amps) {
            snprintf(row, sizeof row,
                     "[audio amps] 0:%x/%x/%x/%x 1:%x/%x/%x/%x 2:%x/%x/%x/%x 3:%x/%x/%x/%x",
                     native_audio_amps[0][0], native_audio_amps[0][1], native_audio_amps[0][2], native_audio_amps[0][3],
                     native_audio_amps[1][0], native_audio_amps[1][1], native_audio_amps[1][2], native_audio_amps[1][3],
                     native_audio_amps[2][0], native_audio_amps[2][1], native_audio_amps[2][2], native_audio_amps[2][3],
                     native_audio_amps[3][0], native_audio_amps[3][1], native_audio_amps[3][2], native_audio_amps[3][3]);
            at = put_line(out, at, cap, row);
        }
        if (&native_audio_service && native_audio_service[0]) {
            snprintf(row, sizeof row,
                     "[audio-svc] st=%d open=%d/%d req=%d/%d map=%d peak=%d/%d",
                     native_audio_service[0], native_audio_service[1], native_audio_service[2],
                     native_audio_service[3], native_audio_service[4], native_audio_service[5],
                     native_audio_service[7] & 0xffff, (native_audio_service[7] >> 16) & 0xffff);
            at = put_line(out, at, cap, row);
        }
        if (&sheng_audio_diag && sheng_audio_diag()) {
            const ShengAudioDiag *d = sheng_audio_diag();
            snprintf(row, sizeof row,
                     "[audio-hal] loads=%u vol=%u sets=%u mix=%u writes=%u frames=%u gaps=%u/%u clk=%u/%d",
                     d->loads, d->volume_milli, d->volume_sets, d->mix_peak,
                     d->writes, d->frames_total, d->gaps, d->gap_frames,
                     d->host_clock, d->host_clock_result);
            at = put_line(out, at, cap, row);
            snprintf(row, sizeof row,
                     "[audio-hal-io] iof=%u ahead=%d..%d skew=%d..%d ov=%u in_miss=%u unk=%u",
                     d->io_frames, d->ahead_min, d->ahead_max, d->skew_min, d->skew_max,
                     d->overlaps, d->in_misses, d->count);
            at = put_line(out, at, cap, row);
            const ShengAudioTrace *tr = (const ShengAudioTrace *)((const uint8_t *)d - SHENG_AUDIO_DIAG_OFFSET + SHENG_AUDIO_TRACE_OFFSET);
            const uint32_t tn = tr->count < SHENG_AUDIO_TRACE_SLOTS ? tr->count : SHENG_AUDIO_TRACE_SLOTS;
            char tbuf[220];
            size_t tpos = (size_t)snprintf(tbuf, sizeof tbuf, "[audio-trace] n=%u", tr->count);
            for (uint32_t ti = 0; ti < tn && tpos + 16 < sizeof tbuf; ++ti) {
                const uint32_t sel = tr->entry[ti][0], info = tr->entry[ti][1];
                if (!(info & 3u)) continue; /* log sets (1) and failures (2) */
                const char c0 = (char)((sel >> 24) & 0x7f), c1 = (char)((sel >> 16) & 0x7f),
                           c2 = (char)((sel >> 8) & 0x7f), c3 = (char)(sel & 0x7f);
                tpos += (size_t)snprintf(tbuf + tpos, sizeof tbuf - tpos, " %u:%c%c%c%c/%x",
                                         info >> 24,
                                         c0 >= 32 ? c0 : '.', c1 >= 32 ? c1 : '.',
                                         c2 >= 32 ? c2 : '.', c3 >= 32 ? c3 : '.', info & 0xffu);
            }
            at = put_line(out, at, cap, tbuf);
        }
    }

    if (&native_mic_stats && native_mic_stats[0]) {
        snprintf(row, sizeof row,
                 "[mic] st=%d prm=%x rail=%d swr=%x link=%x slaves=%x id=%x/%x efuse=%x scp=%x tx=%x va=%x irq=%x rdto=%d ms=%d",
                 native_mic_stats[0], native_mic_stats[1], native_mic_stats[2], native_mic_stats[3],
                 native_mic_stats[4], native_mic_stats[5], native_mic_stats[6], native_mic_stats[7],
                 native_mic_stats[8], native_mic_stats[9], native_mic_stats[10], native_mic_stats[11],
                 native_mic_stats[12], native_mic_stats[14], native_mic_stats[15]);
        at = put_line(out, at, cap, row);
        if (&native_mic_capture && native_mic_capture[0]) {
            snprintf(row, sizeof row,
                     "[mic cap] st=%d status=%d asked=%d back=%d bytes=%d peak=%d mean=%d nonzero=%d",
                     native_mic_capture[0], native_mic_capture[1], native_mic_capture[2], native_mic_capture[3],
                     native_mic_capture[4], native_mic_capture[5], native_mic_capture[6], native_mic_capture[7]);
            at = put_line(out, at, cap, row);
        }
        if (&native_mic_regs) {
            snprintf(row, sizeof row,
                     "[mic regs] tx=%x/%x/%x/%x va=%x/%x/%x swr=%x/%x/%x/%x/%x/%x/%x pin=%x slew=%x",
                     native_mic_regs[0], native_mic_regs[1], native_mic_regs[2], native_mic_regs[3],
                     native_mic_regs[4], native_mic_regs[5], native_mic_regs[6], native_mic_regs[7],
                     native_mic_regs[8], native_mic_regs[9], native_mic_regs[10], native_mic_regs[11],
                     native_mic_regs[12], native_mic_regs[13], native_mic_regs[14], native_mic_regs[15]);
            at = put_line(out, at, cap, row);
        }
    }

    if (&native_touch_diag && (native_touch_diag[2] || native_touch_diag[3])) {
        snprintf(row, sizeof row,
                 "[touch] ver=0x%x pid=0x%x abs=%ux%u bit16=%u raw=%u,%u pkt=0x%08x",
                 native_touch_diag[0], native_touch_diag[1],
                 native_touch_diag[2], native_touch_diag[3], native_touch_diag[4],
                 native_touch_diag[5], native_touch_diag[6], native_touch_diag[7]);
        at = put_line(out, at, cap, row);
    }

    if (&native_wifi_stats && native_wifi_stats[0]) {
        const volatile int32_t *w = native_wifi_stats;
        snprintf(row, sizeof row,
                 "[wifi] st=%d rc=%d pci=0x%x/0x%x msi=%d fw=%d ath=%d/%d sta=%d ch=%d bss=%d mac=%06x%06x",
                 w[0], w[1], (uint32_t)w[2], (uint32_t)w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10],
                 (uint32_t)w[11] & 0xffffffu, (uint32_t)w[12] & 0xffffffu);
        at = put_line(out, at, cap, row);
    }
    if (&native_liuqin_wifi_log && native_liuqin_wifi_log[0]) {
        at = put_line(out, at, cap, "[wifi log]");
        at = put_line(out, at, cap, native_liuqin_wifi_log);
    }

    if (&native_bluetooth_stats && native_bluetooth_stats[0]) {
        const volatile uint64_t *b = native_bluetooth_stats;
        snprintf(row, sizeof row,
                 "[bluetooth] st=%llu err=%lld step=%llu chip=%llx/%llx/%llx fw=%llx/%llx/%llx tx=%llu rx=%llu pwr=%llu",
                 (unsigned long long)b[0], (long long)b[1], (unsigned long long)b[14],
                 (unsigned long long)b[17], (unsigned long long)b[18], (unsigned long long)b[19],
                 (unsigned long long)b[11], (unsigned long long)b[12], (unsigned long long)b[13],
                 (unsigned long long)b[3], (unsigned long long)b[4], (unsigned long long)b[20]);
        at = put_line(out, at, cap, row);
        if (&native_bluetooth_boot_state && &native_bluetooth_processes) {
            snprintf(row, sizeof row,
                     "[bt boot] pins=%x/%x rx0=%u tlv=%u/%u hwerr=%x procs=%u(%u)/%u(%u)",
                     native_bluetooth_boot_state[0], native_bluetooth_boot_state[2],
                     native_bluetooth_boot_state[1],
                     native_bluetooth_boot_state[10] & 0xffffu, native_bluetooth_boot_state[10] >> 16,
                     native_bluetooth_boot_state[11],
                     native_bluetooth_processes[0], native_bluetooth_processes[1],
                     native_bluetooth_processes[2], native_bluetooth_processes[3]);
            at = put_line(out, at, cap, row);
        }
        snprintf(row, sizeof row,
                 "[bluetooth uart] fault=%llx/%llx/%llx/%llx malformed=%llu unmatched=%llu dma=%llu/%llu err=%llu/%llu",
                 (unsigned long long)b[22], (unsigned long long)b[23],
                 (unsigned long long)b[24], (unsigned long long)b[25],
                 (unsigned long long)b[26], (unsigned long long)b[27],
                 (unsigned long long)b[28], (unsigned long long)b[29],
                 (unsigned long long)b[15], (unsigned long long)b[16]);
        at = put_line(out, at, cap, row);
        if (&native_bluetooth_ibs) {
            const volatile uint64_t *ibs = native_bluetooth_ibs;
            snprintf(row, sizeof row,
                     "[bluetooth ibs] wake_ind=%llu wake_ack=%llu sleep_ind=%llu rev=%llu ref=%llu unarm=%llu cto=%llu wakes=%llu",
                     (unsigned long long)ibs[0], (unsigned long long)ibs[1],
                     (unsigned long long)ibs[2], (unsigned long long)ibs[3],
                     (unsigned long long)ibs[4], (unsigned long long)ibs[5],
                     (unsigned long long)ibs[6], (unsigned long long)ibs[7]);
            at = put_line(out, at, cap, row);
        }
        if (&native_bluetooth_discovery) {
            const volatile uint32_t *d = native_bluetooth_discovery;
            snprintf(row, sizeof row,
                     "[bluetooth scan] sent/reply/status inq=%u/%u/%u leg-p=%u/%u/%u leg-e=%u/%u/%u ext-p=%u/%u/%u ext-e=%u/%u/%u rep=%u/%u/%u",
                     d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8],
                     d[9], d[10], d[11], d[12], d[13], d[14], d[15], d[16], d[17]);
            at = put_line(out, at, cap, row);
        }
    }

    if (&native_iokit_busy_text && native_iokit_busy_text[0][0]) {
        snprintf(row, sizeof row, "[iokit] %.190s", native_iokit_busy_text[0]);
        at = put_line(out, at, cap, row);
    }

    if (&native_liuqin_gpu_log && native_liuqin_gpu_log[0]) {
        at = put_line(out, at, cap, "[gpu log]");
        at = put_line(out, at, cap, native_liuqin_gpu_log);
    }
    return at;
}

static void writer(void *arg, wait_result_t wait_result)
{
    (void)arg;
    (void)wait_result;
    thread_set_thread_name(current_thread(), "liuqin-log");
    boot_log_state = 1;
    uint64_t first = 0, blocks = 0;
    const char *why = "open failed";
    for (unsigned attempt = 0; attempt < 20; ++attempt) {
        if (native_ufs_log_open(&first, &blocks, &why)) break;
        IOSleep(500);
    }
    if (!blocks || blocks <= LogSlotFirst + LogSlotBlocks) {
        boot_log_open_refusal = why ? why : "window unavailable";
        boot_log_state = 3;
        return;
    }
    boot_log_first_lba = first;
    const uint32_t slot_count = (uint32_t)((blocks - LogSlotFirst) / LogSlotBlocks);
    static struct boot_log_header h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, "SHLOG001", 8);
    h.version = 5;
    h.header_bytes = sizeof h;
    h.boot_id = log_ticks();
    h.first_lba = first;
    h.window_blocks = (uint32_t)blocks;
    h.msg_first = LogMsgFirst;
    h.msg_blocks = LogMsgBlocks;
    h.slot_first = LogSlotFirst;
    h.slot_blocks = LogSlotBlocks;
    h.slot_count = slot_count;
    h.gpt_open = h.gpt_last = native_ufs_store_gpt_check();
    char tag[32] = "liuqin";
    PE_parse_boot_argn("build-tag", tag, sizeof tag);
    tag[sizeof tag - 1] = '\0';
    strlcpy(h.tag, tag, sizeof h.tag);

    uint64_t freq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!freq) freq = 19200000ULL;
    const uint64_t start = log_ticks();

    boot_log_live = &h;
    boot_log_state = 2;
    uint32_t errors = 0;
    uint64_t hci_committed = 0;
    uint32_t bluetooth_log = 0;
    PE_parse_boot_argn("log-bluetooth", &bluetooth_log, sizeof bluetooth_log);
    const size_t hci_reserve = (bluetooth_log >= 3 && &sheng_bluetooth_hci_dump) ? 16384 : 0;

    for (;;) {
        if (boot_log_panicked) return;
        const uint64_t began = log_ticks();
        const unsigned now = (unsigned)((began - start) / freq);
        int ok = 1;

        if (boot_log_msg_ring) msg_stream_round(&h.msg_resyncs);

        memset(boot_log_buffer, 0, LogSlotBlocks * LogBlock);
        size_t text = compose_slot((char *)boot_log_buffer, LogSlotBlocks * LogBlock - hci_reserve, h.slots_written, now, h.tag, freq);
        uint64_t hci_next = hci_committed;
        if (hci_reserve) {
            text += sheng_bluetooth_hci_dump((char *)boot_log_buffer + text, LogSlotBlocks * LogBlock - text, &hci_next);
        }
        uint32_t slot_used = (uint32_t)(text / LogBlock + 1);
        if (slot_used > LogSlotBlocks) slot_used = LogSlotBlocks;
        ok &= native_ufs_log_write(LogSlotFirst + (uint64_t)(h.slots_written % slot_count) * LogSlotBlocks, slot_used, boot_log_buffer);

        if (!boot_log_msg_ring) {
            h.msg_bytes = copy_msgbuf(boot_log_buffer);
            ok &= native_ufs_log_write(LogMsgFirst, LogMsgBlocks, boot_log_buffer);
            h.msg_mode = 0;
        } else {
            ok &= msg_stream_write();
            const uint64_t cap = (uint64_t)LogMsgBlocks * LogBlock;
            const uint64_t head = msg_stream.written;
            h.msg_mode = 1;
            h.msg_head_lo = (uint32_t)head;
            h.msg_head_hi = (uint32_t)(head >> 32);
            h.msg_bytes = (uint32_t)(head < cap ? head : cap);
        }

        if (ok) {
            ++h.slots_written;
            hci_committed = hci_next;
        } else {
            ++h.write_errors;
        }

        h.uptime_s = now;
        h.rounds = ++boot_log_rounds;
        h.state = boot_log_state;
        if (!(h.rounds % 30)) h.gpt_last = native_ufs_store_gpt_check();
        if (boot_log_panicked) return;

        memset(boot_log_buffer, 0, LogBlock);
        memcpy(boot_log_buffer, &h, sizeof h);
        ok &= native_ufs_log_write(0, 1, boot_log_buffer);
        ok &= native_ufs_log_sync();

        if (!ok) boot_log_errors = ++errors;
        else errors = 0;
        if (errors >= LogMaxErrors) {
            boot_log_state = 3;
            return;
        }
        if (h.gpt_last != h.gpt_open) {
            boot_log_state = 4;
            return;
        }
        IOSleep(LogPeriodMs);
    }
}

extern char *debug_buf_base __attribute__((weak_import));
extern char *debug_buf_ptr __attribute__((weak_import));

void boot_log_panic_flush(void)
{
    if (__atomic_exchange_n(&boot_log_panicked, 1, __ATOMIC_ACQ_REL)) return;
    const struct boot_log_header *live = boot_log_live;
    if (!live || !boot_log_panic_buffer || !native_ufs_log_panic()) return;
    struct boot_log_header h = *live;
    const uint32_t cap = LogMsgBlocks * LogBlock;
    uint32_t n = copy_msgbuf(boot_log_panic_buffer);
    if (&debug_buf_base && &debug_buf_ptr && debug_buf_base && debug_buf_ptr > debug_buf_base) {
        uintptr_t diff = (uintptr_t)(debug_buf_ptr - debug_buf_base);
        if (diff > 16384u) diff = 16384u;
        const char hdr[] = "\n=== PANIC DEBUG_BUF ===\n";
        const uint32_t hdr_len = (uint32_t)(sizeof(hdr) - 1);
        const uint32_t add = hdr_len + (uint32_t)diff;
        if (add < cap) {
            if (n + add > cap) {
                const uint32_t keep = cap - add;
                memmove(boot_log_panic_buffer, boot_log_panic_buffer + (n - keep), keep);
                n = keep;
            }
            memcpy(boot_log_panic_buffer + n, hdr, hdr_len);
            n += hdr_len;
            memcpy(boot_log_panic_buffer + n, debug_buf_base, (size_t)diff);
            n += (uint32_t)diff;
        }
    }
    h.msg_bytes = n;
    h.msg_mode = 0;
    h.rounds++;
    h.state = 5;
    native_ufs_log_write(LogMsgFirst, LogMsgBlocks, boot_log_panic_buffer);
    memset(boot_log_panic_buffer, 0, LogBlock);
    memcpy(boot_log_panic_buffer, &h, sizeof h);
    native_ufs_log_write(0, 1, boot_log_panic_buffer);
    native_ufs_log_sync();
}

/* v7 test framework: the halt path calls this after its [power] lines are in msgbuf. It writes msgbuf and the
 * header (state 6) through the same polled path the panic flush uses, so the last step survives without the writer. */
void boot_log_halt_flush(void)
{
    if (__atomic_exchange_n(&boot_log_panicked, 1, __ATOMIC_ACQ_REL)) return;
    const struct boot_log_header *live = boot_log_live;
    if (!live || !boot_log_panic_buffer || !native_ufs_log_panic()) return;
    struct boot_log_header h = *live;
    h.msg_bytes = copy_msgbuf(boot_log_panic_buffer);
    h.msg_mode = 0;
    h.rounds++;
    h.state = 6;
    native_ufs_log_write(LogMsgFirst, LogMsgBlocks, boot_log_panic_buffer);
    memset(boot_log_panic_buffer, 0, LogBlock);
    memcpy(boot_log_panic_buffer, &h, sizeof h);
    native_ufs_log_write(0, 1, boot_log_panic_buffer);
    native_ufs_log_sync();
}

void boot_log_tick(unsigned now)
{
    (void)now;
    if (__atomic_exchange_n(&boot_log_started, 1, __ATOMIC_ACQ_REL)) return;
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("log", &mode, sizeof mode) || mode != 1) return;
    boot_log_buffer = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
    if (!boot_log_buffer) {
        boot_log_open_refusal = "no log buffer memory";
        boot_log_state = 3;
        return;
    }
    boot_log_panic_buffer = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
    boot_log_msg_ring = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
    if (boot_log_msg_ring) memset(boot_log_msg_ring, 0, LogMsgBlocks * LogBlock);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start_priority(writer, 0, BASEPRI_KERNEL, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}

void boot_log_checkpoint(const char *tag)
{
    (void)tag;
}

/* Kernel-wide Qualcomm TrustZone SMC and PAS transaction serialization so
 * AdspProbe (PAS 1) and LiuqinAdreno ZAP (PAS 13) never race inside TZ. */
static volatile int liuqin_scm_lock_state;
static volatile int liuqin_pas_lock_state;

void native_liuqin_scm_lock(void)
{
    while (__atomic_exchange_n(&liuqin_scm_lock_state, 1, __ATOMIC_ACQUIRE))
        IOSleep(5);
}

void native_liuqin_scm_unlock(void)
{
    __atomic_store_n(&liuqin_scm_lock_state, 0, __ATOMIC_RELEASE);
}

void native_liuqin_pas_lock(void)
{
    while (__atomic_exchange_n(&liuqin_pas_lock_state, 1, __ATOMIC_ACQUIRE))
        IOSleep(10);
}

void native_liuqin_pas_unlock(void)
{
    __atomic_store_n(&liuqin_pas_lock_state, 0, __ATOMIC_RELEASE);
}
