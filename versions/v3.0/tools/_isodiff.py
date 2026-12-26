import hashlib
iso = open('D:/ReyNux3/build/reyaios-10plus.iso', 'rb').read()
tar = open('D:/ReyNux3/build/initrd.tar', 'rb').read()
print('iso', len(iso), 'tar', len(tar), 'tar sha', hashlib.sha256(tar).hexdigest()[:16])

def h(b):
    return hashlib.sha256(b).hexdigest()[:16]

# (a) ISO payload 里的 initrd 副本：CD-LBA 16422（2048B 单位）
off_a = 16422 * 2048
a = iso[off_a:off_a + len(tar)]
print('payload copy @CD-LBA16422:', h(a), 'MATCH' if a == tar else 'DIFF', 'head:', a[:16].hex())

# (b) efiboot.img @CD-LBA 38；其内部 initrd @512B 扇区 19260
off_e = 38 * 2048
efi = iso[off_e:off_e + 65535 * 512]
print('efiboot.img len', len(efi))
off_b = 19260 * 512
b = efi[off_b:off_b + len(tar)]
print('efi inner initrd @sec19260:', h(b), 'MATCH' if b == tar else 'DIFF', 'head:', b[:16].hex())

# (c) efiboot.img 内部 payload 头 @0x900000：读 0x14/0x18 字段
hdr = efi[0x900000:0x900000 + 64]
print('payload hdr[0:64]:', hdr.hex())
lba14 = int.from_bytes(hdr[0x14:0x18], 'little')
sec18 = int.from_bytes(hdr[0x18:0x1C], 'little')
print('hdr 0x14 (initrd lba 512B):', lba14, ' 0x18 (sectors):', sec18, '=> bytes:', sec18 * 512)

# (d) 找 splash 数据在 ISO 两份副本里是否完好
import struct
def tar_head(blob):
    if blob[0:2] == b'BM':
        return 'BM ok'
    return 'head=' + blob[:4].hex()
print('payload copy splash bytes:', tar_head(a[12288:12352]))
print('efi inner splash bytes:', tar_head(b[12288:12352]))
