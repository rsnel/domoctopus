#!/usr/bin/env python3
# gen_modbus_regs.py - generate modbus_regs.c from SMA's HTML Modbus lists
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# usage: gen_modbus_regs.py sb15=SB1.5.html sb40=SB4.0.html si60=SI6.0H.html > modbus_regs.c
#
# Writable registers (RW and WO) and, flagged MB_RO, the read only ones
# (to read them with "?") end up in the table. The three
# documents have different column layouts, columns are found by name.

import html.parser, re, sys
from decimal import Decimal, ROUND_CEILING, ROUND_FLOOR

class TableParser(html.parser.HTMLParser):
    def __init__(self):
        super().__init__()
        self.rows, self.heads = [], []
        self.row = self.cell = None
        self.inhead = False

    def handle_starttag(self, tag, attrs):
        if tag == 'thead': self.inhead = True
        if tag == 'tr': self.row = []
        if tag in ('td', 'th'): self.cell = ['']
        if tag == 'p' and self.cell is not None and self.cell[-1].strip():
            self.cell.append('')
        if tag == 'img' and self.cell is not None:
            alt = dict(attrs).get('alt', '')
            if 'cyclical' in alt: self.cell.append('{CYCLIC}')
            elif 'Guard' in alt: self.cell.append('{GRIDGUARD}')

    def handle_endtag(self, tag):
        if tag == 'thead': self.inhead = False
        if tag in ('td', 'th') and self.row is not None and self.cell is not None:
            self.row.append([x.strip() for x in self.cell if x.strip()])
            self.cell = None
        if tag == 'tr' and self.row is not None:
            (self.heads if self.inhead else self.rows).append(self.row)
            self.row = None

    def handle_data(self, data):
        if self.cell is not None: self.cell[-1] += data

def column(header, *candidates):
    for c in candidates:
        if c in header: return header.index(c)
    raise SystemExit('none of the columns %s found in %s' % (candidates, header))

TYPES = { 'U16': (1, 'MB_U16'), 'S16': (1, 'MB_S16'), 'U32': (2, 'MB_U32'),
          'S32': (2, 'MB_S32'), 'U64': (4, 'MB_U64') }

# data format -> (C format, decimals)
FORMATS = { 'FIX0': ('MB_FIX', 0), 'FIX1': ('MB_FIX', 1), 'FIX2': ('MB_FIX', 2),
            'FIX3': ('MB_FIX', 3), 'FIX4': ('MB_FIX', 4), 'TEMP': ('MB_FIX', 1),
            'Dauer': ('MB_FIX', 0), 'DT': ('MB_FIX', 0), 'RAW': ('MB_FIX', 0),
            'TM': ('MB_TM', 0), 'TAGLIST': ('MB_TAG', 0),
            'FUNKTION_SEC': ('MB_TAG', 0) }

TAG_RE = re.compile(r'^(\d+):\s*(.*?)\s*(?:\(([^()]*)\))?\s*$')
RANGE_RE = re.compile(r'^(-?[\d.]+)\s*(\S*)\s+to\s+(-?[\d.]+)\s*(\S*)$')

def parse_tags(cells):
    tags = []
    for c in cells:
        m = TAG_RE.match(c)
        if not m: return None
        tags.append((int(m.group(1)), m.group(3) or '', m.group(2)))
    return tags

def parse_range(text, decimals):
    t = text.replace('\xa0', ' ').replace('−', '-').replace(',', '.').replace('+', '').strip()
    m = RANGE_RE.match(t)
    if not m: return None
    scale = Decimal(10)**decimals
    lo = (Decimal(m.group(1))*scale).to_integral_value(ROUND_CEILING)
    hi = (Decimal(m.group(3))*scale).to_integral_value(ROUND_FLOOR)
    return int(lo), int(hi), m.group(2) or m.group(4)

def cstr(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'

def load(path):
    p = TableParser()
    p.feed(open(path, encoding='utf-8').read())
    hdr = [' '.join(c) for c in p.heads[-1]]
    c_reg = column(hdr, 'Register adresse SMA', 'SMA Modbus Register Adress')
    c_cnt = column(hdr, 'Number of contiguous SMA registers', 'Number of contiguous SMA Modbus Registers')
    c_typ = column(hdr, 'Data type SMA', 'SMA Modbus Data Type')
    c_fmt = column(hdr, 'Data format SMA', 'SMA Modbus Data Format')
    c_acc = column(hdr, 'Access SMA', 'SMA Modbus Access')
    c_rng = column(hdr, 'Value range SMA', 'Value Range / Unit / Set values')
    c_nam = column(hdr, 'Objekt name SMA', 'Name (SMA Speedwire)')
    c_unt = hdr.index('Unit') if 'Unit' in hdr else None

    regs, skipped = {}, []
    for r in p.rows:
        if len(r) != len(hdr): continue
        flags = set(x for c in r for x in c if x.startswith('{'))
        val = lambda i: [x for x in r[i] if not x.startswith('{')]
        acc = val(c_acc)
        if not acc or acc[0] not in ('RW', 'WO', 'RO'): continue
        addr, typ, fmt = int(val(c_reg)[0]), val(c_typ)[0], val(c_fmt)[0]
        name = ' '.join(val(c_nam))
        if typ not in TYPES or fmt not in FORMATS:
            skipped.append('%d (%s %s %s)' % (addr, typ, fmt, name))
            continue
        nregs, ctype = TYPES[typ]
        assert int(val(c_cnt)[0]) == nregs, (path, addr)
        cfmt, dec = FORMATS[fmt]
        rng = val(c_rng)
        tags = rng_info = None
        unit = ' '.join(val(c_unt)) if c_unt is not None else ''
        if cfmt == 'MB_TAG':
            tags = parse_tags(rng) if rng and rng != ['-'] else []
            if tags is None:
                skipped.append('%d (unparsable tag list, %s)' % (addr, name))
                continue
            if fmt == 'FUNKTION_SEC' and not tags:
                skipped.append('%d (function without values, %s)' % (addr, name))
                continue
        elif len(rng) == 1:
            rng_info = parse_range(rng[0], dec)
            if rng_info and not unit: unit = rng_info[2]
        if unit == '-': unit = ''
        if fmt == 'TEMP' and not unit: unit = '°C'
        e = dict(addr=addr, ctype=ctype, cfmt=cfmt, dec=dec, wo=acc[0] == 'WO', ro=acc[0] == 'RO',
                 cyclic='{CYCLIC}' in flags, gridguard='{GRIDGUARD}' in flags,
                 range=rng_info, tags=tags or [], name=name, unit=unit)
        if addr in regs:
            # same register listed more than once (curve points, time zones)
            o = regs[addr]
            assert (o['ctype'], o['cfmt'], o['dec']) == (e['ctype'], e['cfmt'], e['dec']), (path, addr)
            seen = set(t[0] for t in o['tags'])
            o['tags'] += [t for t in e['tags'] if t[0] not in seen]
            o['cyclic'] |= e['cyclic']
            o['ro'] &= e['ro']
            o['gridguard'] |= e['gridguard']
        else:
            regs[addr] = e
    return [regs[a] for a in sorted(regs)], skipped

def emit(model, regs, out):
    for e in regs:
        if e['tags']:
            out.append('static const mb_tag_t tags_%s_%d[] = {' % (model, e['addr']))
            for v, abbr, text in e['tags']:
                out.append('\t{ %d, %s, %s },' % (v, cstr(abbr), cstr(text)))
            out.append('};\n')
    out.append('static const mb_reg_t regs_%s[] = {' % model)
    for e in regs:
        flags = [f for f, b in (('MB_WO', e['wo']), ('MB_RO', e['ro']), ('MB_CYCLIC', e['cyclic']),
            ('MB_GRIDGUARD', e['gridguard']), ('MB_RANGE', e['range'] is not None)) if b]
        lo, hi = (e['range'][0], e['range'][1]) if e['range'] else (0, 0)
        tags = ('tags_%s_%d, %d' % (model, e['addr'], len(e['tags']))) if e['tags'] else 'NULL, 0'
        out.append('\t{ %d, %s, %s, %d, %s, %dLL, %dLL, %s, %s, %s },' % (e['addr'],
            e['ctype'], e['cfmt'], e['dec'], '|'.join(flags) or '0', lo, hi, tags,
            cstr(e['name']), cstr(e['unit'])))
    out.append('};\n')
    out.append('const mb_model_t mb_model_%s = { "%s", regs_%s, ARRAY_SIZE(regs_%s) };\n'
            % (model, model, model, model))

def main():
    out = ['/* modbus_regs.c - SMA modbus registers (writable, and read only ones to read with "?")',
           ' *',
           ' * GENERATED by gen_modbus_regs.py from the SMA Modbus lists, do not edit',
           ' * by hand. Licensed under the GPL like the rest of domoctopus.',
           ' */',
           '#include <stddef.h>', '#include "codec.h"', '#include "modbus_regs.h"', '']
    for arg in sys.argv[1:]:
        model, path = arg.split('=', 1)
        regs, skipped = load(path)
        out.append('/* %s: %d registers (%d writable) from %s' % (model, len(regs),
            sum(1 for e in regs if not e['ro']), path.split('/')[-1]))
        if skipped:
            out.append(' * not supported (strings, IP addresses, hidden, ...): ' + ', '.join(skipped))
        out.append(' */')
        emit(model, regs, out)
        print('%s: %d registers, %d skipped' % (model, len(regs), len(skipped)), file=sys.stderr)
    print('\n'.join(out))

main()
