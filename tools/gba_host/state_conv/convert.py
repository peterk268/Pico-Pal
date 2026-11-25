"""Device GBA save state -> gba_host state (see layout.c).
usage: convert.py LAYOUT_ARM.bin LAYOUT_HOST.bin DEVICE.sta OUT.state"""
import struct
import sys


def table(path):
    raw = open(path, 'rb').read()
    rows = []
    for i in range(0, len(raw) - 11, 12):
        off, size, ptr = struct.unpack_from('<III', raw, i)
        rows.append((off, size, ptr))
        if size == 0:
            break
    return rows


arm, host = table(sys.argv[1]), table(sys.argv[2])
assert len(arm) == len(host), 'layout tables differ in length'
arm_size, host_size = arm[-1][0], host[-1][0]
data = open(sys.argv[3], 'rb').read()
SHELL_HDR = 16   # save_state_header_t (sd.h): magic, version, payload_size, crc32
magic, version, payload = struct.unpack_from('<4sII', data, 0)
assert magic == b'GBA1', 'not a device GBA state'
st = data[SHELL_HDR:SHELL_HDR + payload]
smagic, sver, ssize, _ = struct.unpack_from('<IIII', st, 0)   # gba_state.c state_hdr_t
assert ssize == arm_size, f'the state says gba_t is {ssize} B, the device layout {arm_size}'
g_dev = st[16:16 + arm_size]
g_host = bytearray(host_size)
for (ao, asz, ptr), (ho, hsz, _) in zip(arm[:-1], host[:-1]):
    if ptr:
        continue   # the loader keeps the running instance's
    assert asz == hsz, f'member at device offset {ao}: {asz} B there, {hsz} B on the host'
    g_host[ho:ho + hsz] = g_dev[ao:ao + asz]
out = struct.pack('<IIII', smagic, sver, host_size, 0) + bytes(g_host) + st[16 + arm_size:]
open(sys.argv[4], 'wb').write(out)
print(f'gba_t {arm_size} B (device) -> {host_size} B (host); state {len(out)} B')
