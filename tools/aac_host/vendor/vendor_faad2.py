# Vendor the AAC-LC subset of FAAD2 into the firmware tree and apply the
# Pico Pal patches. usage: python3 -I vendor_faad2.py <pristine faad2 clone> <dest ext/faad2>
import sys, os, shutil, subprocess
src, dst = sys.argv[1], sys.argv[2]
here = os.path.dirname(os.path.abspath(__file__))
assert not os.path.exists(dst), dst + ' exists'

C = ['bits', 'cfft', 'common', 'decoder', 'drc', 'error', 'filtbank', 'huffman', 'is', 'mdct',
     'mp4', 'ms', 'output', 'pns', 'pulse', 'specrec', 'syntax', 'tns']
H = ['analysis', 'bits', 'cfft', 'cfft_tab', 'common', 'drc', 'error', 'filtbank', 'fixed', 'huffman',
     'ic_predict', 'iq_table', 'is', 'kbd_win', 'lt_predict', 'mdct', 'mdct_tab', 'mp4', 'ms', 'output',
     'pns', 'pulse', 'sine_win', 'specrec', 'structs', 'syntax', 'tns']
CB = ['hcb', 'hcb_1', 'hcb_2', 'hcb_3', 'hcb_4', 'hcb_5', 'hcb_6', 'hcb_7', 'hcb_8', 'hcb_9',
      'hcb_10', 'hcb_11', 'hcb_sf']

os.makedirs(dst + '/libfaad/codebook'); os.makedirs(dst + '/include')
for f in ('COPYING', 'AUTHORS'):
    shutil.copy(os.path.join(src, f), dst)
shutil.copy(src + '/include/neaacdec.h', dst + '/include/')
for n in C: shutil.copy('%s/libfaad/%s.c' % (src, n), dst + '/libfaad/')
for n in H: shutil.copy('%s/libfaad/%s.h' % (src, n), dst + '/libfaad/')
for n in CB: shutil.copy('%s/libfaad/codebook/%s.h' % (src, n), dst + '/libfaad/codebook/')

before = {n: open('%s/libfaad/%s' % (dst, n)).read() for n in os.listdir(dst + '/libfaad') if n.endswith(('.c', '.h'))}
for p in ('patch_faad_stack.py', 'patch_faad_alloc.py'):
    subprocess.run([sys.executable, '-I', os.path.join(here, p), dst], check=True)

# GPLv2 s2(a): modified files carry a prominent notice of the change
for n, old in sorted(before.items()):
    path = '%s/libfaad/%s' % (dst, n)
    s = open(path).read()
    if s != old:
        open(path, 'w').write('/* Modified for Pico Pal, 2026: see ext/faad2/README.md (Local changes). */\n' + s)
        print('modified', n)
