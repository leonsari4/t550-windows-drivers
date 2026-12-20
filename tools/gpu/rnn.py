# reads freedreno rnndb XML (a3xx.xml, adreno_common.xml, adreno_pm4.xml) and packs register values by name
import sys, struct, xml.etree.ElementTree as ET
NS = '{http://nouveau.freedesktop.org/}'
class Rnn:
    def __init__(self, files):
        self.regs, self.enums, self.bitsets = {}, {}, {}
        roots = [ET.parse(f).getroot() for f in files]
        for r in roots:
            for e in r.iter(NS + 'enum'):
                self.enums.setdefault(e.get('name'), {}).update({v.get('name'): int(v.get('value'), 0) for v in e.findall(NS + 'value') if v.get('value')})
            for b in r.iter(NS + 'bitset'):
                self.bitsets[b.get('name')] = b
        for r in roots:
            for d in r.iter(NS + 'domain'):
                if d.get('name') in ('A3XX', 'AXXX'):
                    self._walk(d, 0, d.get('name'))
    def _walk(self, node, base, dom):
        for c in node:
            t = c.tag[len(NS):]
            if t == 'reg32':
                o = base + int(c.get('offset'), 0)
                self.regs.setdefault(c.get('name'), (o, c, 1))
            elif t == 'array':
                o, st, n = base + int(c.get('offset'), 0), int(c.get('stride', '0'), 0), int(c.get('length', '1'), 0)
                for i in range(n):
                    for rr in c.findall(NS + 'reg32'):
                        self.regs.setdefault('%s%d_%s' % (c.get('name'), i, rr.get('name')), (o + i * st + int(rr.get('offset'), 0), rr, 1))
    def fields(self, el):
        out = {}
        for f in el.findall(NS + 'bitfield'):
            out[f.get('name')] = f
        ty = el.get('type')
        if ty in self.bitsets:
            for f in self.bitsets[ty].findall(NS + 'bitfield'):
                out.setdefault(f.get('name'), f)
        return out
    def reg(self, name):
        return self.regs[name][0]
    def val(self, name, **kw):
        el = self.regs[name][1]
        fs = self.fields(el)
        v = 0
        for k, x in kw.items():
            if k not in fs:
                raise KeyError('%s has no field %s (has %s)' % (name, k, list(fs)))
            v |= self.field(fs[k], x, name + '.' + k)
        return v
    def field(self, f, x, what):
        if f.get('pos') is not None:
            lo = hi = int(f.get('pos'))
        else:
            lo, hi = int(f.get('low')), int(f.get('high'))
        ty = f.get('type', 'uint')
        shr = int(f.get('shr', '0'))
        if isinstance(x, str):
            ok = [e for e in self.enums.get(ty, {})]
            if x not in ok:
                raise KeyError('%s: %s not in enum %s' % (what, x, ty))
            n = self.enums[ty][x]
        elif ty == 'float':
            if hi - lo + 1 == 16:
                n = struct.unpack('<H', struct.pack('<e', x))[0]
            else:
                n = struct.unpack('<I', struct.pack('<f', x))[0]
        elif ty in ('fixed', 'ufixed'):
            n = int(round(x * (1 << int(f.get('radix')))))
        elif ty == 'boolean':
            n = 1 if x else 0
        else:
            n = int(x)
        if shr:
            if n & ((1 << shr) - 1):
                raise ValueError('%s: %#x not aligned to shr %d' % (what, n, shr))
            n >>= shr
        w = hi - lo + 1
        mask = (1 << w) - 1
        if ty not in ('fixed', 'int') and (n < 0 or n > mask):
            raise ValueError('%s: %s does not fit %d bits' % (what, x, w))
        return (n & mask) << lo
    def enum(self, e, v):
        return self.enums[e][v]
