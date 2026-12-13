import struct
import sys

def inspect_pe(path):
    data = open(path, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    machine = struct.unpack_from("<H", data, pe + 4)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    dd = opt + (112 if magic == 0x20B else 96)
    imp_rva, imp_sz = struct.unpack_from("<II", data, dd + 8)
    so = opt + opt_sz
    secs = [struct.unpack_from("<8sIIIIIIHHI", data, so + i * 40) for i in range(nsec)]

    def r2o(rva):
        for s in secs:
            if s[2] <= rva < s[2] + max(s[1], s[3]):
                return rva - s[2] + s[4]
        return None

    dlls = []
    if imp_rva:
        off = r2o(imp_rva)
        while True:
            ilt_rva, ts, fwd, name_rva, iat_rva = struct.unpack_from("<IIIII", data, off)
            if name_rva == 0:
                break
            name_off = r2o(name_rva)
            dll_name = data[name_off:].split(b"\0", 1)[0].decode("ascii", "replace")
            dlls.append(dll_name)
            off += 20
    print(f"{path}: machine=0x{machine:04X}, imports={dlls}")

for p in sys.argv[1:]:
    inspect_pe(p)
