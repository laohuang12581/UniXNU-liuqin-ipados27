#!/usr/bin/env python3
"""Build Linux v7.0.14 ath11k PCI/MHI for Xiaomi Pad 6 Pro (liuqin, SM8475, QCA6490)
using UniXNU/Ath12kWifi's shared station ABI, targeting arm64e iPadOS 27 (24A446).

Also generates build/liuqin-wifi/LiuqinWifiInputs.h from configs/liuqin-wifi-sm8475.json.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def find_tool(name):
    for cand in (
        f'/opt/homebrew/opt/llvm/bin/{name}',
        f'/usr/local/opt/llvm/bin/{name}',
        shutil.which(name) or '',
    ):
        if cand and Path(cand).is_file():
            return cand
    return subprocess.check_output(['xcrun', '-f', name], text=True).strip()


def generate_inputs_header(profile_path, out_header):
    profile = json.loads(profile_path.read_text())
    if profile['soc'] != 'SM8475' or profile['pci']['device'] != 0x1103:
        raise RuntimeError('SM8475 QCA6490 profile required')
    header = (
        'struct PongWifiPhyEntry {unsigned off,value,delay;};\n'
        'static constexpr PongWifiPhyEntry kPongWifiPhy[]={\n'
        + ''.join('{%d,%d,%d},\n' % tuple(e) for e in profile['pcie']['phy_sequence'])
        + '};\n'
        'struct PongWifiRail {const char *name;unsigned mv,maxMv,ppid,type,subtype;};\n'
        'static constexpr PongWifiRail kPongWifiRails[]={\n'
    )
    # Use the exact 5 WLAN supplies from liuqin-mainline.dts wcn6855-pmu + 2 PCIe0 PHY LDOs.
    liuqin_rails = {'smpe2', 'smpb11', 'smpb10', 'smpc1', 'smpb12'}
    for e in profile['rails']:
        if e['resource'] not in liuqin_rails:
            continue
        physical = e.get('physical', {})
        ppid = (physical.get('spmi_slave', 0) << 8) | physical.get('peripheral', 0)
        header += '{%s,%d,%d,%d,%d,%d},\n' % (
            json.dumps(e['resource']),
            (e['request'][0] + 999) // 1000,
            e['request'][1] // 1000,
            ppid,
            physical.get('type', 0),
            physical.get('subtype', 0),
        )
    for e in profile['pcie']['analogue_rails']:
        header += '{%s,%d,%d,0,0,0},\n' % (
            json.dumps(e['resource']),
            (e['microvolts'] + 999) // 1000,
            e['microvolts'] // 1000,
        )
    header += '};\n'
    domain = profile['pcie']['power_domain']
    header += 'static constexpr unsigned kPongPcieCollapseVote=%du,kPongPcieCollapseMask=%du;\n' % (
        domain['collapse_vote'] - 0x100000,
        1 << domain['collapse_bit'],
    )
    pcie = profile['pcie']
    for name, value in (
        ('kPongPciePhyStatus', pcie['phy_status_offset']),
        ('kPongPciePhyStatusMask', 1 << pcie['phy_status_bit']),
        ('kPongPciePhyPowerDown', pcie['phy_power_down_offset']),
        ('kPongPcieAuxMhz', pcie['aux_clock_mhz']),
        ('kPongPcieEpLatencyMs', pcie['endpoint_latency_ms']),
        ('kPongPcieTargetSpeed', pcie['target_link_speed']),
        ('kPongPciePerstDelayUs', pcie['perst_delay_us']),
    ):
        header += f'static constexpr unsigned {name}={value}u;\n'
    out_header.write_text(header)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--linux', type=Path, default=Path(os.environ.get('LIUQIN_LINUX_ATH11K') or ''))
    p.add_argument('--shared', type=Path, default=Path(os.environ.get('LIUQIN_ATH12K_SHARED') or ''))
    p.add_argument('--output-dir', type=Path, default=None)
    p.add_argument('--jobs', type=int, default=4)
    a = p.parse_args()

    device = Path(os.environ.get('UNIXNU_DEVICE') or ROOT).resolve()
    out = (a.output_dir or (ROOT / 'build/liuqin-wifi')).resolve()
    out.mkdir(parents=True, exist_ok=True)
    generate_inputs_header(device / 'configs/liuqin-wifi-sm8475.json', out / 'PongWifiInputs.h')

    linux = a.linux.resolve() if str(a.linux) else Path('/nonexistent')
    shared = a.shared.resolve() if str(a.shared) else Path('/nonexistent')
    if not (linux / 'drivers/net/wireless/ath/ath11k/pci.c').is_file():
        raise RuntimeError(f'Linux ath11k PCI sources required at {linux}')
    for file in ('include/nw_abi.h', 'shim/src/lx_rt.c', 'src/nw_sta.c'):
        if not (shared / file).is_file():
            raise RuntimeError(f'UniXNU Ath12kWifi shared ABI required: {shared / file}')

    source = linux / 'drivers/net/wireless/ath/ath11k'
    gen = out / 'ath11k'
    gen.mkdir(exist_ok=True)
    for f in source.glob('*'):
        if f.suffix not in ('.c', '.h') or f.name == 'trace.h':
            continue
        target = gen / f.name
        if target.exists() or target.is_symlink():
            target.unlink()
        target.symlink_to(f)
    traces = sorted({v for f in source.glob('*.[ch]') for v in re.findall(r'\btrace_ath11k_[a-z0-9_]+', f.read_text())})
    (gen / 'trace.h').write_text(
        '\n'.join('#define ' + n + '(...) ' + ('0' if n.endswith('_enabled') else '((void)0)') for n in traces) + '\n'
    )
    spectral = out / 'spectral_common.h'
    if spectral.exists() or spectral.is_symlink():
        spectral.unlink()
    spectral.symlink_to(source.parent / 'spectral_common.h')

    for name in ('core.h', 'dp_rx.c'):
        content = (source / name).read_text().replace('unsigned long jiffies;', 'unsigned long bp_jiffies;').replace(
            'bp_stats->jiffies', 'bp_stats->bp_jiffies'
        )
        (gen / name).unlink()
        (gen / name).write_text(content)

    pc = (source / 'pci.c').read_text()
    for old, new in (
        ('static int ath11k_pci_init(void)', 'int pong_ath11k_pci_init(void)'),
        ('static void ath11k_pci_exit(void)', 'void pong_ath11k_pci_exit(void)'),
        ('module_exit(ath11k_pci_exit);', 'module_exit(pong_ath11k_pci_exit);'),
    ):
        if pc.count(old) != 1:
            raise RuntimeError('Linux PCI entry differs: ' + old)
        pc = pc.replace(old, new)
    (gen / 'pci.c').unlink()
    (gen / 'pci.c').write_text(pc)

    # Select board data file by actual QMI chip/board ID (matches Xiaomi/Qualcomm modem image/qca6490/bdwlan*).
    core = (gen / 'core.c').read_text()
    needle = '\tbd->fw = ath11k_core_firmware_request(ab, name);'
    replacement = r"""    char pong_bdf[48];
    if (!strcmp(name, ATH11K_DEFAULT_BOARD_FILE)) {
        u32 id = ab->qmi.target.board_id;
        const char *prefix = (ab->qmi.target.chip_id & 0x10) ? "bdwlang" : "bdwlan";
        if (id == 0xff) snprintf(pong_bdf, sizeof pong_bdf, "%s.elf", prefix);
        else if (id < 0xff) snprintf(pong_bdf, sizeof pong_bdf, "%s.e%02x", prefix, id);
        else snprintf(pong_bdf, sizeof pong_bdf, "bdwlan%02x.e%02x", (id >> 8) & 255, id & 255);
        name = pong_bdf;
        ath11k_info(ab, "liuqin: actual QMI board firmware %s\n", name);
    }
""" + needle
    if core.count(needle) != 1:
        raise RuntimeError('ath11k BDF request ABI differs')
    (gen / 'core.c').unlink()
    (gen / 'core.c').write_text(core.replace(needle, replacement))

    # Route all WCN6855 REO hash buckets to SW1 (reo_dst_ring[0]) so single-queue
    # polling never delivers one TCP flow out of order across 4 REO rings.
    hw_src = (source / 'hw.c').read_text()
    reo_old = (
        'static void ath11k_hw_wcn6855_reo_setup(struct ath11k_base *ab)\n'
        '{\n'
        '\tu32 reo_base = HAL_SEQ_WCSS_UMAC_REO_REG;\n'
        '\tu32 val;\n'
        '\t/* Each hash entry uses four bits to map to a particular ring. */\n'
        '\tu32 ring_hash_map = HAL_HASH_ROUTING_RING_SW1 << 0 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW2 << 4 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW3 << 8 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW4 << 12 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 16 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW2 << 20 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW3 << 24 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW4 << 28;'
    )
    reo_new = (
        'static void ath11k_hw_wcn6855_reo_setup(struct ath11k_base *ab)\n'
        '{\n'
        '\tu32 reo_base = HAL_SEQ_WCSS_UMAC_REO_REG;\n'
        '\tu32 val;\n'
        '\t/* Route all 16 REO hash buckets to SW1 (reo_dst_ring[0]) to prevent cross-ring TCP reordering. */\n'
        '\tu32 ring_hash_map = HAL_HASH_ROUTING_RING_SW1 << 0 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 4 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 8 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 12 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 16 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 20 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 24 |\n'
        '\t\tHAL_HASH_ROUTING_RING_SW1 << 28;'
    )
    if hw_src.count(reo_old) != 1:
        raise RuntimeError(f'ath11k WCN6855 REO hash map ABI differs (count={hw_src.count(reo_old)})')
    (gen / 'hw.c').unlink()
    (gen / 'hw.c').write_text(hw_src.replace(reo_old, reo_new))

    # Clear cached ar->hw_rate_code on disassoc / early vdev stop and guard
    # start_vdev_delay against applying a stale 2.4 GHz CCK management rate
    # to a 5/6 GHz vdev (which triggers QCA6490 MHI_CB_EE_RDDM on 5 GHz Auth TX
    # after a 2.4 GHz -> 5 GHz reconnect).
    mac_src = (source / 'mac.c').read_text()
    disassoc_old = '\tarvif->is_up = false;\n\n\tmemset(&arvif->rekey_data, 0, sizeof(arvif->rekey_data));'
    disassoc_new = '\tarvif->is_up = false;\n\tar->hw_rate_code = 0;\n\n\tmemset(&arvif->rekey_data, 0, sizeof(arvif->rekey_data));'
    if mac_src.count(disassoc_old) != 1:
        raise RuntimeError(f'ath11k mac.c disassoc marker differs (count={mac_src.count(disassoc_old)})')
    mac_src = mac_src.replace(disassoc_old, disassoc_new, 1)

    stop_old = '\tarvif->is_started = false;\n\n\t/* TODO: Setup ps and cts/rts protection */\n\treturn 0;\n}'
    stop_new = '\tarvif->is_started = false;\n\tar->hw_rate_code = 0;\n\n\t/* TODO: Setup ps and cts/rts protection */\n\treturn 0;\n}'
    if mac_src.count(stop_old) != 1:
        raise RuntimeError(f'ath11k mac.c stop_vdev_early marker differs (count={mac_src.count(stop_old)})')
    mac_src = mac_src.replace(stop_old, stop_new, 1)

    rate_old = (
        '\t/* Reconfigure hardware rate code since it is cleared by firmware.\n'
        '\t */\n'
        '\tif (ar->hw_rate_code > 0) {\n'
        '\t\tu32 vdev_param = WMI_VDEV_PARAM_MGMT_RATE;'
    )
    rate_new = (
        '\t/* Reconfigure hardware rate code since it is cleared by firmware,\n'
        '\t * but never apply a stale 2.4 GHz CCK rate on a 5/6 GHz vdev.\n'
        '\t */\n'
        '\tif (ar->hw_rate_code > 0 &&\n'
        '\t    arvif->chanctx.def.chan &&\n'
        '\t    arvif->chanctx.def.chan->band != NL80211_BAND_2GHZ &&\n'
        '\t    (((ar->hw_rate_code >> ATH11K_RC_PREAMBLE_OFFSET) & 0x7) == WMI_RATE_PREAMBLE_CCK))\n'
        '\t\tar->hw_rate_code = 0;\n'
        '\tif (ar->hw_rate_code > 0) {\n'
        '\t\tu32 vdev_param = WMI_VDEV_PARAM_MGMT_RATE;'
    )
    if mac_src.count(rate_old) != 1:
        raise RuntimeError(f'ath11k mac.c start_vdev_delay rate marker differs (count={mac_src.count(rate_old)})')
    mac_src = mac_src.replace(rate_old, rate_new, 1)
    (gen / 'mac.c').unlink()
    (gen / 'mac.c').write_text(mac_src)

    mac = (shared / 'src/nw_mac80211.c').read_text()
    mac += r"""
struct ieee80211_sta *ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw, const u8 *addr, const u8 *local) {
    if (hw != g_hw || !g_sta || !ether_addr_equal(g_sta->addr, addr)) return 0;
    for (int i = 0; i < g_nvif; ++i) if (!local || ether_addr_equal(g_vif[i]->addr, local)) return g_sta;
    return 0;
}
void ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work) { if (hw == g_hw) lx_queue_work(work); }
"""
    (out / 'nw_mac80211_pong.c').write_text(mac)

    pinned = out / 'pinned'
    pinned.mkdir(exist_ok=True)
    # Match UniXNU/Ath12kWifi tools/pin-headers.sh verbatim.
    same_path_headers = (
        'linux/mhi.h', 'linux/ieee80211.h', 'linux/soc/qcom/qmi.h', 'linux/jhash.h',
        'linux/netdev_features.h', 'linux/kconfig.h', 'linux/rbtree.h',
        'linux/rbtree_types.h', 'linux/rbtree_augmented.h', 'linux/once_lite.h',
        'linux/fips.h', 'linux/if_arp.h', 'uapi/linux/if_arp.h',
        'kunit/visibility.h', 'kunit/static_stub.h', 'crypto/arc4.h', 'crypto/aes.h',
        'linux/acpi_amd_wbrf.h', 'linux/mpls.h', 'uapi/linux/mpls.h',
        'linux/device/faux.h', 'linux/units.h', 'net/cfg80211-wext.h',
        'net/cfg80211.h', 'net/regulatory.h', 'net/codel.h', 'net/codel_impl.h',
        'net/ieee80211_radiotap.h', 'net/fq.h', 'net/fq_impl.h',
        'net/dropreason.h', 'net/dropreason-core.h',
    )
    inputs = {h: h for h in same_path_headers}
    inputs.update({
        'linux/nl80211.h': 'uapi/linux/nl80211.h',
        'linux/rfkill.h': 'uapi/linux/rfkill.h',
        'uapi/linux/rfkill.h': 'uapi/linux/rfkill.h',
        'net/mac80211.real.h': 'net/mac80211.h',
    })
    inputs.update({
        str(f.relative_to(linux / 'include')): str(f.relative_to(linux / 'include'))
        for f in (linux / 'include/linux').glob('ieee80211-*.h')
    })
    for target, name in inputs.items():
        src = linux / 'include' / name
        if not src.is_file():
            raise RuntimeError('Missing Linux public header: ' + str(src))
        dest = pinned / target
        dest.parent.mkdir(parents=True, exist_ok=True)
        if dest.exists() or dest.is_symlink():
            dest.unlink()
        dest.symlink_to(src)

    netdev_src = (linux / 'include/linux/netdevice.h').read_text()
    netdev_blocks = []
    for ename in ('netdev_priv_flags', 'netdev_stat_type', 'netdev_cmd'):
        m = re.search(r'enum ' + ename + r'\s*\{.*?\};', netdev_src, re.S)
        if not m:
            raise RuntimeError('Missing upstream netdevice enum: ' + ename)
        netdev_blocks.append(m.group())
    (pinned / 'linux/netdevice_enums.h').write_text(
        '/* SPDX-License-Identifier: GPL-2.0 */\n'
        '#ifndef NW_NETDEVICE_ENUMS_H\n#define NW_NETDEVICE_ENUMS_H\n'
        + '\n'.join(netdev_blocks) + '\n#endif\n'
    )

    mhi = out / 'mhi'
    mhi.mkdir(exist_ok=True)
    for name in ('init.c', 'main.c', 'pm.c', 'boot.c', 'internal.h'):
        dest = mhi / name
        if dest.exists() or dest.is_symlink():
            dest.unlink()
        dest.symlink_to(linux / 'drivers/bus/mhi/host' / name)
    (mhi / 'trace.h').write_text((shared / 'shim/mhi/trace.h').read_text())
    common = out / 'common.h'
    if common.exists() or common.is_symlink():
        common.unlink()
    common.symlink_to(linux / 'drivers/bus/mhi/common.h')

    clang = subprocess.check_output(['xcrun', '-f', 'clang'], text=True).strip()
    resource = subprocess.check_output([clang, '-print-resource-dir'], text=True).strip() + '/include'
    overlay = device / 'drivers/LiuqinWifi/ath11k/compat'
    flags = [
        '-target', 'arm64e-apple-ios27.0', '-mkernel', '-Os', '-g0', '-ffreestanding',
        '-fno-builtin', '-fno-common', '-fno-strict-aliasing', '-fwrapv', '-fno-stack-protector',
        '-fno-delete-null-pointer-checks', '-mgeneral-regs-only', '-std=gnu11',
        '-Wno-incompatible-pointer-types', '-Wno-error', '-Wno-unused-value',
        '-nostdinc', '-isystem', str(shared / 'shim/libc'), '-isystem', resource,
        '-I', str(overlay), '-include', 'PongCompat.h', '-I', str(shared / 'shim/include'),
        '-I', str(shared / 'include'), '-I', str(pinned), '-I', str(shared / 'src'),
        '-I', str(gen), '-I', str(out), '-I', str(source.parent), '-DCONFIG_ATH11K_PCI=1',
        '-DLX_BOOT_SETTLE_MS=0',
    ]
    ath = 'core hal hal_tx hal_rx wmi mac reg htc qmi dp dp_tx dp_rx ce peer dbring hw pcic fw p2p mhi pci'.split()
    jobs = [(gen / (n + '.c'), out / ('ath11k_' + n + '.o'), []) for n in ath]
    jobs += [(mhi / (n + '.c'), out / ('mhi_' + n + '.o'), ['-I', str(mhi)]) for n in ('init', 'main', 'pm', 'boot')]

    sta = (shared / 'src/nw_sta.c').read_text()
    begin = sta.index('static void make_nonce(u8 *out) {')
    end = sta.index('static void derive_ptk(void)', begin)
    sta = sta[:begin] + 'extern void PongWifiRandom(void *, size_t);\nstatic void make_nonce(u8 *out) { PongWifiRandom(out, 32); }\n' + sta[end:]
    # ath11k (non-MLO) implements .bss_info_changed instead of .link_info_changed / .vif_cfg_changed.
    # Route both calls through bss_info_changed when the MLO callbacks are NULL to avoid jumping to 0x0 on join.
    bss_helpers = (
        'static inline void nw_link_info_changed(struct ieee80211_hw *hw, struct ieee80211_vif *vif, '
        'struct ieee80211_bss_conf *info, u64 changed) {\n'
        '    if (g_ops->link_info_changed) g_ops->link_info_changed(hw, vif, info, changed);\n'
        '    else if (g_ops->bss_info_changed) g_ops->bss_info_changed(hw, vif, info, changed);\n'
        '}\n'
        'static inline void nw_vif_cfg_changed(struct ieee80211_hw *hw, struct ieee80211_vif *vif, u64 changed) {\n'
        '    if (g_ops->vif_cfg_changed) g_ops->vif_cfg_changed(hw, vif, changed);\n'
        '    else if (g_ops->bss_info_changed) g_ops->bss_info_changed(hw, vif, &vif->bss_conf, changed);\n'
        '}\n'
    )
    marker = 'static int add_station(void) {'
    assert marker in sta, 'nw_sta.c add_station marker missing'
    sta = sta.replace(marker, bss_helpers + marker, 1)
    assert 'g_ops->link_info_changed(' in sta and 'g_ops->vif_cfg_changed(' in sta
    sta = sta.replace('g_ops->link_info_changed(', 'nw_link_info_changed(')
    sta = sta.replace('g_ops->vif_cfg_changed(', 'nw_vif_cfg_changed(')

    # 1) Advertise WMM Information Element in AssocReq after HT/VHT IEs (standard
    #    802.11 IE ordering: HT=45, VHT=191, Vendor/WMM=221) whenever HT is enabled,
    #    matching sta->wme = true so APs negotiate QoS + HT/VHT A-MPDU properly.
    wmm_target = '  if (g_vht_ie_len) skb_put_data(skb, g_vht_ie, g_vht_ie_len);'
    wmm_repl = (
        '  if (g_vht_ie_len) skb_put_data(skb, g_vht_ie, g_vht_ie_len);\n'
        '  if (g_ht_ie_len) {\n'
        '    static const u8 wmm_ie[] = { 0xdd, 7, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00 };\n'
        '    skb_put_data(skb, wmm_ie, sizeof wmm_ie);\n'
        '  }'
    )
    assert wmm_target in sta, 'nw_sta.c g_vht_ie_len marker missing'
    sta = sta.replace(wmm_target, wmm_repl, 1)

    # 2) Allow 64-frame RX A-MPDU aggregation (keep chanctx rx_chains=1 for stability).
    agg_target = 'sta->max_rx_aggregation_subframes = 8;'
    assert agg_target in sta, 'nw_sta.c max_rx_aggregation_subframes marker missing'
    sta = sta.replace(agg_target, 'sta->max_rx_aggregation_subframes = 64;', 1)

    # 3) Handle 802.11 Block Ack (ADDBA Request / DELBA) Action frames so ath11k
    #    programs REO RX BA windows instead of running non-aggregated batch=1.
    deauth_target = '  if ((ieee80211_is_deauth(m->frame_control) || ieee80211_is_disassoc(m->frame_control)) && C.state >= NW_STA_AUTH) {'
    addba_handler = (
        '  if (C.state >= NW_STA_ASSOC && C.sta && ((fc & 0x00fc) == 0x00d0) && skb->len >= 30) {\n'
        '    const u8 *ab = skb->data + 24;\n'
        '    if (ab[0] == 3 && ab[1] == 0 && skb->len >= 33) { /* ADDBA Request */\n'
        '      u8 token = ab[2];\n'
        '      u16 capab = (u16)ab[3] | ((u16)ab[4] << 8);\n'
        '      u16 timeout = (u16)ab[5] | ((u16)ab[6] << 8);\n'
        '      u16 ssn_ctrl = (u16)ab[7] | ((u16)ab[8] << 8);\n'
        '      u16 tid = (capab >> 2) & 0xf;\n'
        '      u16 buf_size = (capab >> 6) & 0x3ff;\n'
        '      u16 ssn = ssn_ctrl >> 4;\n'
        '      bool amsdu = (capab & 1) != 0;\n'
        '      if (!buf_size || buf_size > 64) buf_size = 64;\n'
        '      int rc = -EOPNOTSUPP;\n'
        '      if (g_ops->ampdu_action) {\n'
        '        struct ieee80211_ampdu_params ap;\n'
        '        memset(&ap, 0, sizeof ap);\n'
        '        ap.action = IEEE80211_AMPDU_RX_START;\n'
        '        ap.sta = C.sta; ap.tid = tid; ap.ssn = ssn; ap.buf_size = buf_size;\n'
        '        ap.amsdu = amsdu; ap.timeout = timeout;\n'
        '        rc = g_ops->ampdu_action(g_hw, g_vif, &ap);\n'
        '      }\n'
        '      u16 status = rc ? 37 : 0;\n'
        '      u16 rcap = (amsdu ? 1u : 0u) | (1u << 1) | ((tid & 0xfu) << 2) | ((buf_size & 0x3ffu) << 6);\n'
        '      struct sk_buff *resp = new_frame(64);\n'
        '      if (resp) {\n'
        '        mgmt_header(resp, IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION);\n'
        '        u8 *rb = skb_put(resp, 9);\n'
        '        rb[0] = 3; rb[1] = 1; rb[2] = token;\n'
        '        rb[3] = status & 0xff; rb[4] = status >> 8;\n'
        '        rb[5] = rcap & 0xff; rb[6] = rcap >> 8;\n'
        '        rb[7] = timeout & 0xff; rb[8] = timeout >> 8;\n'
        '        tx_frame(resp);\n'
        '      }\n'
        '      lx_log(6, "wifi: ADDBA req tid=%u ssn=%u win=%u amsdu=%d -> rc=%d", tid, ssn, buf_size, amsdu ? 1 : 0, rc);\n'
        '      return;\n'
        '    }\n'
        '    if (ab[0] == 3 && ab[1] == 2 && skb->len >= 30) { /* DELBA */\n'
        '      u16 param = (u16)ab[2] | ((u16)ab[3] << 8);\n'
        '      u16 tid = (param >> 12) & 0xf;\n'
        '      if ((param & (1u << 11)) && g_ops->ampdu_action) {\n'
        '        struct ieee80211_ampdu_params ap;\n'
        '        memset(&ap, 0, sizeof ap);\n'
        '        ap.action = IEEE80211_AMPDU_RX_STOP;\n'
        '        ap.sta = C.sta; ap.tid = tid;\n'
        '        g_ops->ampdu_action(g_hw, g_vif, &ap);\n'
        '      }\n'
        '      lx_log(6, "wifi: DELBA tid=%u init=%u", tid, (param >> 11) & 1);\n'
        '      return;\n'
        '    }\n'
        '  }\n'
    )
    assert deauth_target in sta, 'nw_sta.c deauth marker missing'
    sta = sta.replace(deauth_target, addba_handler + deauth_target, 1)

    (out / 'nw_sta_pong.c').write_text(sta)

    common_sources = [
        'src/nw_crypto.c', 'src/nw_mac80211.c', 'src/nw_net.c', 'src/nw_netdev.c',
        'src/nw_pci.c', 'src/nw_qrtr.c', 'src/nw_qrtr_mhi.c', 'src/nw_sta.c',
        'src/nw_events.c', 'src/nw_control.c', 'src/nw_control_wire.c',
        'shim/src/lx_rt.c', 'shim/src/mhi_hook.c',
    ]
    jobs += [
        ((out / 'nw_sta_pong.c') if n == 'src/nw_sta.c'
         else (out / 'nw_mac80211_pong.c') if n == 'src/nw_mac80211.c'
         else shared / n,
         out / ('shared_' + Path(n).stem + '.o'), [])
        for n in common_sources
    ]
    jobs += [(linux / 'lib/rbtree.c', out / 'rbtree.o', [])]
    jobs += [(linux / ('drivers/soc/qcom/' + n + '.c'), out / (n + '.o'), []) for n in ('qmi_interface', 'qmi_encdec')]
    jobs += [(device / 'drivers/LiuqinWifi/ath11k/PongAth11k.c', out / 'PongAth11k.o', [])]

    def compile_one(job):
        src, obj, extra = job
        cmd = [clang, *flags, *extra, '-c', str(src), '-o', str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        (out / (obj.stem + '.log')).write_text(r.stdout + r.stderr)
        if r.returncode:
            print(f'FAIL {obj.name}:\n{(r.stdout + r.stderr)[-1200:]}', file=sys.stderr)
        return obj.name if r.returncode else None

    with ThreadPoolExecutor(a.jobs) as pool:
        failed = [r for r in pool.map(compile_one, jobs) if r]
    if failed:
        raise SystemExit('ath11k compile failures: ' + ', '.join(failed))

    archive = out / 'libLiuqinAth11k.a'
    linked = out / 'ath11k-combined.o'
    subprocess.run(['xcrun', 'ld', '-r', '-arch', 'arm64e', *[str(o) for _, o, _ in jobs], '-o', str(linked)], check=True)

    nm = find_tool('llvm-nm')
    objcopy = find_tool('llvm-objcopy')
    undefined = subprocess.check_output([nm, '-u', '-j', str(linked)], text=True).splitlines()
    allowed = {
        '_PongWifiRandom', '_bzero', '_memcmp', '_memcpy', '_memmove', '_memset',
        '_snprintf', '_strchr', '_strcmp', '_strlen', '_strncmp', '_strncpy', '_strtoul', '_vsnprintf',
    }
    extra_undef = sorted(set(undefined) - allowed)
    if extra_undef:
        raise RuntimeError('unimplemented ath11k imports: ' + repr(extra_undef))

    exports = {'_PongWifiRandom', '_nw_wifi_where'}
    defined = subprocess.check_output([nm, '--defined-only', '--extern-only', '-j', str(linked)], text=True).splitlines()
    renames = {n: '_pong11_' + n[1:] for n in defined if not n.startswith('_nw_wifi_') and n not in exports}
    mapping = out / 'symbol-map.txt'
    mapping.write_text(''.join(k + ' ' + v + '\n' for k, v in renames.items()))
    namespaced = out / 'LiuqinAth11k-linked.o'
    subprocess.run([objcopy, '--redefine-syms=' + str(mapping), str(linked), str(namespaced)], check=True)
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'libtool', '-static', '-o', str(archive), str(namespaced)], check=True)
    print(f'Built {archive}')


if __name__ == '__main__':
    main()
