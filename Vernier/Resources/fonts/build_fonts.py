#!/usr/bin/env python3
"""Builds CHARM's embedded legend faces from Inter 4.0 (SIL Open Font License 1.1, see OFL.txt).

The subset keeps Basic Latin, Latin-1 Supplement, Latin Extended-A and the few symbols the panel uses, and makes the tabular figures (Inter's
'tnum' alternates) the default digits, so numeric readouts do not jitter as values change (JUCE cannot switch
OpenType features on). Usage:  python3 build_fonts.py /path/to/Inter-Regular.otf /path/to/Inter-SemiBold.otf
Requires fontTools (pip install fonttools).
"""
import os, sys
from fontTools import subset
from fontTools.ttLib import TTFont

HERE = os.path.dirname(os.path.abspath(__file__))
UNICODES = (list(range(0x20, 0x7F)) + list(range(0xA0, 0x180))
            + [0x2009, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x2190, 0x2191, 0x2192,
               0x2193, 0x2212, 0x2248, 0x2264, 0x2265, 0x25B2, 0x25BC])

def tnum_map(font):
    gsub = font['GSUB'].table
    lookups = set()
    for rec in gsub.FeatureList.FeatureRecord:
        if rec.FeatureTag == 'tnum':
            lookups.update(rec.Feature.LookupListIndex)
    mapping = {}
    for i in lookups:
        lk = gsub.LookupList.Lookup[i]
        for st in lk.SubTable:
            if lk.LookupType == 7:
                st = st.ExtSubTable
            if hasattr(st, 'mapping'):
                mapping.update(st.mapping)
    return mapping

def build(src, dst):
    font = TTFont(src)
    opts = subset.Options()
    opts.layout_features = ['kern', 'calt', 'case', 'ccmp', 'locl', 'mark', 'mkmk', 'tnum']
    opts.name_IDs = ['*']
    opts.name_languages = ['*']
    opts.notdef_outline = True
    sub = subset.Subsetter(opts)
    sub.populate(unicodes=UNICODES)
    sub.subset(font)
    mapping = tnum_map(font)
    changed = 0
    for table in font['cmap'].tables:
        for cp, glyph in list(table.cmap.items()):
            if chr(cp).isdigit() and glyph in mapping:
                table.cmap[cp] = mapping[glyph]
                changed += 1
    font.save(dst)
    print(f'{os.path.basename(dst)}: {os.path.getsize(dst)} bytes, {changed} digit mappings made tabular')

if __name__ == '__main__':
    regular, semibold = sys.argv[1:3]
    build(regular, os.path.join(HERE, 'Inter-Regular.otf'))
    build(semibold, os.path.join(HERE, 'Inter-SemiBold.otf'))
