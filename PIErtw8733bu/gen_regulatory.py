#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
"""Usage: gen_regulatory.py OUTPUT. Generate 2G receive masks and transmit ceilings."""
import importlib.util
from pathlib import Path
import sys

sys.dont_write_bytecode = True
root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('pie_reg_generator', root/'regulatory/generate.py')
generator = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = generator
spec.loader.exec_module(generator)


def receive_mask(rules):
    mask = 0
    for channel in range(1,15):
        frequency = 2484 if channel == 14 else 2407 + channel*5
        lo, hi = frequency*1000-10000, frequency*1000+10000
        if any(rule.low_khz <= lo and rule.high_khz >= hi and rule.bandwidth_khz >= 20000 for rule in rules):
            mask |= 1 << (channel-1)
    return mask


def transmit_rules(rules):
    mask,ceilings = 0,[]
    for channel in range(1,15):
        frequency = 2484 if channel == 14 else 2407+channel*5
        lo,hi = frequency*1000-10000,frequency*1000+10000
        active = [r.eirp_mbm//25 for r in rules if r.low_khz<=lo and r.high_khz>=hi and
                  r.bandwidth_khz>=20000 and not r.restricted]
        if active and channel<14:
            mask |= 1<<(channel-1)
            ceilings.append(max(-128,min(127,min(active))))
        else: ceilings.append(-128)
    return mask,ceilings


def generate():
    db, license_text = generator.verified_inputs(root/'src/wireless-regdb/db.txt',
                                                root/'src/wireless-regdb/LICENSE',
                                                root/'regulatory/upstream.json')
    countries = generator.parse(db)
    if '00' not in countries or not receive_mask(countries['00']):
        raise ValueError('missing world receive domain')
    if '*/' in license_text:
        raise ValueError('unrepresentable source notice')
    lines = ['/*', ' * SPDX-License-Identifier: ISC']
    lines += [' * '+line for line in license_text.strip().splitlines()]
    lines += [' */', 'static const struct r33_domain r33_domains[] = {']
    for country in sorted(countries):
        mask,ceilings = transmit_rules(countries[country])
        lines.append("\t{{'%s','%s'}, 0x%04x, 0x%04x, {%s}}," %
                     (*country,receive_mask(countries[country]),mask,','.join(str(x) for x in ceilings)))
    lines += ['};','']
    return '\n'.join(lines)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('usage: gen_regulatory.py OUTPUT')
    try:
        Path(sys.argv[1]).write_text(generate())
    except (OSError,ValueError,KeyError) as error:
        sys.exit(f'receive regulatory generation: {error}')
