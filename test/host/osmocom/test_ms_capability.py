#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The MS network and radio access capability FW89's GMM announces, decoded with pycrate.

The values are taken from third_party/osmocom/patches/gmm-ms-capabilities.patch (the lines it
adds), so the test checks what the build sends: GEA/0 only, no PFC, SMS over dedicated channels
only; GSM E and GSM 1800, GPRS multislot class 1, A5/1, and none of 8PSK, EGPRS, DTM, HSCSD, ECSD,
UMTS or GERAN feature package 1 (TS 24.008 10.5.5.12, 10.5.5.12a).

The circuit-switched side: the mobile app's support defaults as patches/mobile-no-a5-2.patch leaves
them offer A5/1 and neither A5/2 nor A5/3 (Classmark 2, TS 24.008 10.5.1.6); test/emu/telephony.py
--both decodes the classmarks the phone sends on the air.
"""
import json
import re
import sys
from pathlib import Path

from pycrate_csn1dir.ms_network_capability_value_part import ms_network_capability_value_part
from pycrate_csn1dir.ms_ra_capability_value_part import ms_ra_capability_value_part

PATCHES = Path(__file__).resolve().parents[3] / 'third_party/osmocom/patches'
PATCH = PATCHES / 'gmm-ms-capabilities.patch'
SUPPORT_PATCH = PATCHES / 'mobile-no-a5-2.patch'
DATA_PATCH = PATCHES / 'mobile-no-data-channels.patch'
HALF_RATE_PATCH = PATCHES / 'mobile-no-half-rate.patch'


def leaves(node, out):
    """(name, value) of every named field, depth first, in order."""
    if isinstance(node, dict):
        for k, v in node.items():
            if isinstance(v, str):
                out.append((k, v))
            else:
                out.append((k, None))
                leaves(v, out)
    elif isinstance(node, list):
        for v in node:
            if isinstance(v, str):
                out.append(('choice', v))  # the bits that chose a CSN.1 alternative
            else:
                leaves(v, out)
    return out


def decode(csn, data):
    obj = csn.clone()
    obj.from_bytes(data)
    return leaves(json.loads(obj.to_json()), [])


def main():
    added = '\n'.join(l[1:] for l in PATCH.read_text().splitlines() if l.startswith('+') and not l.startswith('+++'))
    net = bytes(int(b, 16) for b in re.search(r'ms_net_cap\[\] = \{ ([^}]*) \}', added).group(1).split(','))
    ra = bytes(int(b, 16) for b in re.search(r'ra\[\] = \{ ([^}]*) \}', added).group(1).split(','))
    failures = []

    def expect(what, got, want):
        if got != want:
            failures.append(f'{what}: {got!r}, expected {want!r}')

    n = dict(decode(ms_network_capability_value_part, net))
    expect('GEA/1', n.get('gea1_bits'), '0')
    for i in range(2, 8):
        expect(f'GEA/{i}', n.get(f'gea_{i}'), '0')
    expect('SMS via dedicated channels', n.get('sm_capabilities_via_dedicated_channels'), '1')
    expect('SMS via GPRS', n.get('sm_capabilities_via_gprs_channels'), '0')
    expect('PFC feature mode', n.get('pfc_feature_mode'), '0')
    expect('revision level', n.get('revision_level_indicator'), '1')
    expect('SoLSA', n.get('solsa_capability'), '0')
    expect('LCS VA', n.get('lcs_va_capability'), '0')

    r = decode(ms_ra_capability_value_part, ra)
    names = [k for k, _ in r]
    values = [(k, v) for k, v in r if v is not None]
    expect('access technologies', [v for k, v in values if k == 'access_technology_type' or (k == 'choice' and len(v) == 4)], ['0001', '1111', '0011'])
    expect('GMSK power classes', [v for k, v in values if k in ('rf_power_capability', 'gmsk_power_class')],
           ['100', '001'])
    expect('GPRS multislot class', [v for k, v in values if k == 'gprs_multislot_class'], ['00001'])
    expect('GPRS extended dynamic allocation',
           [v for k, v in values if k == 'gprs_extended_dynamic_allocation_capability'], ['0'])
    expect('A5 bits', [v for k, v in values if re.fullmatch(r'a5_\d', k)], ['1', '0', '0', '0', '0', '0', '0'])
    expect('8PSK power class of GSM 1800', [v for k, v in values if k == '_8psk_power_class'], ['00'])
    for absent in ('hscsd_multislot_class', 'ecsd_multislot_class', 'egprs_multislot_class',
                   'dtm_gprs_multi_slot_class', '_8psk_power_capability', 'high_multislot_capability',
                   'extended_dtm_gprs_multi_slot_class', 'multiple_tbf_capability'):
        if absent in names:
            failures.append(f'{absent} present')
    for zero in ('umts_fdd_radio_access_technology_capability', 'umts_3_84_mcps_tdd_radio_access_technology_capability',
                 'cdma_2000_radio_access_technology_capability', 'umts_1_28_mcps_tdd_radio_access_technology_capability',
                 'geran_feature_package_1', 'modulation_based_multislot_class_support', 'ps', 'vgcs', 'vbs'):
        expect(zero, [v for k, v in values if k == zero], ['0'])

    # The hunk's new side: its context and added lines.
    support = '\n'.join(l[1:] for l in SUPPORT_PATCH.read_text().split('\n@@', 1)[1].splitlines()[1:]
                        if l[:1] in (' ', '+'))
    a5 = {int(k): int(v) for k, v in re.findall(r'sup->a5_(\d) = (\d);', support)}
    expect('circuit-switched A5/1-3', [a5.get(i) for i in (1, 2, 3)], [1, 0, 0])
    flags = dict(re.findall(r'sup->(\w+) = (\d);', support))
    for name in ('r_gsm', 'er_gsm', 'half_v3', 'full_v3'):
        expect(name, flags.get(name), '0')
    expect('E-GSM', flags.get('e_gsm'), '1')

    expect('GSM HR', re.findall(r'^\+#define SIEGSM_HALF_RATE (\d)$', HALF_RATE_PATCH.read_text(), re.M), ['0'])
    data = re.findall(r'^\+.*sup->csd_tch_(\w+) = (\d);', DATA_PATCH.read_text(), re.M)
    expect('data channels', data, [(rate, '0') for rate in ('f96', 'f48', 'h48', 'f24', 'h24')])

    for f in failures:
        print(f'FAIL {f}')
    print(f'{"FAIL" if failures else "PASS"} ms capability: network {net.hex()}, radio access {ra.hex()}')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
