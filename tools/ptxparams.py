import re, sys, glob, os
d = sys.argv[1]
for f in sorted(glob.glob(os.path.join(d, "*.ptx"))):
    t = open(f, "rb").read().decode("latin1")
    bases = {"launch_param_0": 0}
    for m in re.finditer(r"mov\.b64 (%rd\d+), launch_param_0;", t):
        bases[m.group(1)] = 0
    for m in re.finditer(r"add\.[su]64 (%rd\d+), (%rd\d+), (-?\d+);", t):
        if m.group(2) in bases and m.group(1) not in bases:
            bases[m.group(1)] = bases[m.group(2)] + int(m.group(3))
    offs = {}
    for m in re.finditer(r"ld\.param\.([\w.]+) [^,]+(?:, %\w+\})?, \[([%\w]+)(?:\+(-?\d+))?\];", t):
        b = m.group(2); o = int(m.group(3) or 0)
        if b in bases:
            offs.setdefault(bases[b] + o, set()).add(m.group(1))
        else:
            offs.setdefault(("?", b, o), set()).add(m.group(1))
    gl = sorted(set(int(m.group(1) or 0) for m in re.finditer(r"ld\.global\.f32 %f\d+, \[%rd\d+(?:\+(\d+))?\];", t)))
    print(os.path.basename(f))
    print("  params:", ", ".join("%s:%s" % (k, "/".join(sorted(v))) for k, v in sorted(offs.items(), key=lambda kv: (isinstance(kv[0], tuple), kv[0]))))
    print("  global f32 offsets:", gl)
