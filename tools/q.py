"""idalib multi-tool. usage: q.py <db.i64> <outdir> cmd args... [-- cmd args...]
cmds:
  strs <regex>            strings matching regex + xref functions
  dec <ea> [<ea>...]      decompile functions -> outdir/<ea>.c
  exports
  dis <ea> <count>        disassemble count instrs from ea
  disf <ea>               disassemble whole function -> outdir/<ea>.asm
  xto <ea>                xrefs to
  bytes <ea> <n>          hex dump
  callers <ea>
  find <hexbytes>         binary search
"""
import idapro, sys, os, re
dbp = sys.argv[1]; outdir = sys.argv[2]
os.makedirs(outdir, exist_ok=True)
idapro.open_database(dbp, False)
import ida_auto, ida_funcs, ida_hexrays, ida_lines, idautils, idc, ida_bytes, ida_nalt, ida_entry, ida_segment, ida_name, ida_strlist
ida_auto.auto_wait()
ida_hexrays.init_hexrays_plugin()
base = ida_nalt.get_imagebase()
out = []
def P(*a):
    out.append(" ".join(str(x) for x in a))
def fn(ea):
    f = ida_funcs.get_func(ea)
    return f.start_ea if f else None
def rva(ea): return "%#x" % (ea - base)
_strs = None
def allstrs():
    global _strs
    if _strs is None:
        s = idautils.Strings(default_setup=False)
        s.setup(strtypes=[ida_nalt.STRTYPE_C, ida_nalt.STRTYPE_C_16], minlen=4)
        _strs = [(x.ea, str(x)) for x in s]
    return _strs
def cmd_strs(args):
    rx = re.compile(args[0], re.I)
    for ea, v in allstrs():
        if rx.search(v):
            refs = []
            for x in idautils.XrefsTo(ea, 0):
                f = fn(x.frm)
                refs.append("%#x(in %s)" % (x.frm, ("%#x" % f) if f else "?"))
            P("%#x %r <- %s" % (ea, v, ", ".join(refs)))
def cmd_dec(args):
    for a in args:
        ea = int(a, 0)
        f = ida_funcs.get_func(ea)
        if not f:
            P("no func at", a); continue
        try:
            c = ida_hexrays.decompile(f.start_ea)
            txt = ida_lines.tag_remove(str(c))
        except Exception as e:
            txt = "DECOMPILE ERROR %s" % e
        p = os.path.join(outdir, "%x.c" % f.start_ea)
        with open(p, "w", encoding="utf8") as fh:
            fh.write("// func %#x (rva %s) size %#x\n" % (f.start_ea, rva(f.start_ea), f.end_ea - f.start_ea))
            fh.write(txt)
        P("dec %#x -> %s (%d lines)" % (f.start_ea, p, txt.count("\n")))
def cmd_exports(args):
    for i in range(ida_entry.get_entry_qty()):
        o = ida_entry.get_entry_ordinal(i)
        ea = ida_entry.get_entry(o)
        P("%#x ord %d %s" % (ea, o, ida_entry.get_entry_name(o)))
def dis_range(ea, end=None, count=None):
    lines = []
    n = 0
    while ea != idc.BADADDR and (end is None or ea < end) and (count is None or n < count):
        lines.append("%#x  %s" % (ea, idc.generate_disasm_line(ea, 0)))
        ea = idc.next_head(ea); n += 1
    return lines
def cmd_dis(args):
    for l in dis_range(int(args[0], 0), count=int(args[1], 0)): P(l)
def cmd_disf(args):
    for a in args:
        ea = int(a, 0); f = ida_funcs.get_func(ea)
        if not f: P("no func", a); continue
        lines = []
        for c in idautils.Chunks(f.start_ea):
            lines += dis_range(c[0], end=c[1]); lines.append("; ---- chunk end")
        p = os.path.join(outdir, "%x.asm" % f.start_ea)
        open(p, "w", encoding="utf8").write("\n".join(lines))
        P("disf %#x -> %s (%d lines)" % (f.start_ea, p, len(lines)))
def cmd_xto(args):
    for a in args:
        ea = int(a, 0)
        for x in idautils.XrefsTo(ea, 0):
            f = fn(x.frm)
            P("%#x <- %#x (in %s) type %d  %s" % (ea, x.frm, ("%#x" % f) if f else "?", x.type, idc.generate_disasm_line(x.frm, 0)))
def cmd_bytes(args):
    ea = int(args[0], 0); n = int(args[1], 0)
    b = ida_bytes.get_bytes(ea, n) or b""
    for i in range(0, len(b), 16):
        ch = b[i:i+16]
        P("%#x  %-48s %s" % (ea + i, ch.hex(" "), "".join(chr(c) if 32 <= c < 127 else "." for c in ch)))
def cmd_find(args):
    needle = bytes.fromhex("".join(args))
    for i in range(ida_segment.get_segm_qty()):
        seg = ida_segment.getnseg(i)
        data = ida_bytes.get_bytes(seg.start_ea, seg.size()) or b""
        j = data.find(needle)
        while j >= 0:
            P("found %#x (%s)" % (seg.start_ea + j, ida_segment.get_segm_name(seg)))
            j = data.find(needle, j + 1)
def cmd_segs(args):
    for i in range(ida_segment.get_segm_qty()):
        seg = ida_segment.getnseg(i)
        P(ida_segment.get_segm_name(seg), "%#x-%#x" % (seg.start_ea, seg.end_ea))
    P("imagebase %#x" % base)
def cmd_vt(args):
    ea = int(args[0], 0); n = int(args[1], 0) if len(args) > 1 else 80
    import ida_funcs
    for i in range(n):
        q = ida_bytes.get_qword(ea + 8*i)
        f = ida_funcs.get_func(q)
        if not f: 
            P("  +%d (%#x): %#x  <not func>" % (8*i, 8*i, q)); 
            if i > 0: break
            continue
        # collect string refs in function
        ss = []
        for h in idautils.FuncItems(f.start_ea):
            for x in idautils.DataRefsFrom(h):
                t = idc.get_str_type(x)
                if t is not None and t >= 0:
                    s = idc.get_strlit_contents(x, -1, t)
                    if s and len(s) > 5: ss.append(s.decode("utf8", "replace")[:60])
        P("  +%d (%#x): %#x size %#x  %s" % (8*i, 8*i, q, f.end_ea - f.start_ea, " | ".join(dict.fromkeys(ss))[:300]))
def cmd_dxto(args):
    for a in args:
        ea = int(a, 0)
        for x in idautils.DataRefsTo(ea):
            P("%#x <- data/ref %#x  %s" % (ea, x, idc.generate_disasm_line(x, 0)))
def cmd_name(args):
    for a in args:
        ea = idc.get_name_ea_simple(a)
        P(a, "%#x" % ea)
def cmd_decrange(args):
    s = int(args[0], 0); e = int(args[1], 0); name = args[2]
    p = os.path.join(outdir, name)
    n = 0
    with open(p, "w", encoding="utf8") as fh:
        for fea in idautils.Functions(s, e):
            f = ida_funcs.get_func(fea)
            try:
                txt = ida_lines.tag_remove(str(ida_hexrays.decompile(fea)))
            except Exception as ex:
                txt = "DECOMPILE ERROR %s" % ex
            fh.write("\n// ===== func %#x (rva %s) size %#x =====\n" % (fea, rva(fea), f.end_ea - f.start_ea))
            fh.write(txt + "\n"); n += 1
    P("decrange -> %s (%d funcs)" % (p, n))
cmds = {k[4:]: v for k, v in list(globals().items()) if k.startswith("cmd_")}
try:
    args = sys.argv[3:]
    groups = [[]]
    for a in args:
        if a == "++": groups.append([])
        else: groups[-1].append(a)
    for g in groups:
        if not g: continue
        P("### " + " ".join(g))
        cmds[g[0]](g[1:])
finally:
    idapro.close_database(False)
    rp = os.path.join(outdir, "_last.txt")
    open(rp, "w", encoding="utf8").write("\n".join(out))
    sys.stdout.write("\n".join(out) + "\n")
