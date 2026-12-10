"""Static extraction of CUDA fatbin blobs embedded in nvngx_latewarp.dll (no code execution).
usage: fatbin.py <dll> <outdir>"""
import sys, struct, os
dll = open(sys.argv[1], "rb").read()
outdir = sys.argv[2]; os.makedirs(outdir, exist_ok=True)
# PE section table
pe = struct.unpack_from("<I", dll, 0x3C)[0]
nsec = struct.unpack_from("<H", dll, pe + 6)[0]
opt = struct.unpack_from("<H", dll, pe + 20)[0]
sec = pe + 24 + opt
secs = []
for i in range(nsec):
    name, vsz, va, rsz, rp = struct.unpack_from("<8sIIII", dll, sec + 40 * i)
    secs.append((va, vsz, rp, rsz))
def off(rva):
    for va, vsz, rp, rsz in secs:
        if va <= rva < va + max(vsz, rsz):
            return rp + rva - va
    raise ValueError(hex(rva))
def lz4_block(src, outlen):
    out = bytearray(); i = 0; n = len(src)
    while i < n:
        tok = src[i]; i += 1
        ll = tok >> 4
        if ll == 15:
            while True:
                b = src[i]; i += 1; ll += b
                if b != 255: break
        out += src[i:i + ll]; i += ll
        if i >= n: break
        o = src[i] | (src[i + 1] << 8); i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]; i += 1; ml += b
                if b != 255: break
        ml += 4
        st = len(out) - o
        for k in range(ml):
            out.append(out[st + k])
    return bytes(out)
blobs = {"A_kernel72_scatter": (0xA58A0, 0xAF590), "B_kernel80": (0x871E0, 0xA5890), "C_kernel88": (0xAF5A0, 0xB34C8), "D_kernel96": (0xB34D0, 0xBE928)}
for name, (rva, szrva) in blobs.items():
    size = struct.unpack_from("<I", dll, off(szrva))[0]
    b = dll[off(rva): off(rva) + size]
    magic, ver, hsz, total = struct.unpack_from("<IHHQ", b, 0)
    print("== %s rva %#x size %#x magic %#x ver %d hdr %#x total %#x" % (name, rva, size, magic, ver, hsz, total))
    p = hsz; idx = 0
    while p < hsz + total:
        kind, unk1, ehsz, esz, csz, unk2, minor, major, arch, noff, nlen, flags, zero, dsz = struct.unpack_from("<HHIQIIHHIIIQQQ", b, p)
        payload = b[p + ehsz: p + ehsz + esz]
        print("  entry %d @%#x kind %d hdr %#x size %#x csz %#x ver %d.%d arch sm_%d flags %#x dsz %#x" % (idx, p, kind, ehsz, esz, csz, major, minor, arch, flags, dsz))
        ext = {1: "ptx", 2: "elf"}.get(kind, "bin")
        data = payload
        if dsz and (flags & 0x2000):
            try:
                data = lz4_block(payload[:csz] if csz else payload, dsz)
                print("    decompressed %d (expected %d)" % (len(data), dsz))
            except Exception as e:
                print("    lz4 fail", e)
        open(os.path.join(outdir, "%s_e%d_sm%d.%s" % (name, idx, arch, ext)), "wb").write(data)
        p += ehsz + esz; idx += 1
