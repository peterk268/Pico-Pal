# Make every allocation that FAAD2 performs in an LC-only (LC_ONLY_DECODER +
# DISABLE_SBR) build fail cleanly instead of writing through NULL.
# usage: python3 -I patch_faad_alloc.py <faad2 root>
import sys, re
root = sys.argv[1] + '/libfaad/'

def sub(path, old, new, count=1):
    s = open(root + path).read()
    n = s.count(old)
    assert n == count, '%s: expected %d of %r, found %d' % (path, count, old, n)
    open(root + path, 'w').write(s.replace(old, new))

# --- a zeroing allocator that tolerates failure
sub('common.h', 'void *faad_malloc(size_t size);\n',
    'void *faad_malloc(size_t size);\nvoid *faad_zalloc(size_t size); /* Pico Pal: malloc + zero, NULL on failure */\n')
sub('common.c', 'void faad_free(void *b)\n',
    'void *faad_zalloc(size_t size)\n{\n    void *p = faad_malloc(size);\n    if (p) memset(p, 0, size);\n    return p;\n}\n\nvoid faad_free(void *b)\n')

# --- new error code 35: out of memory
sub('error.h', '#define NUM_ERROR_MESSAGES 35', '#define NUM_ERROR_MESSAGES 36')
sub('error.c', '    "Long term prediction not initialised"\n',
    '    "Long term prediction not initialised",\n    "Out of memory"\n')

# --- per-channel buffers, allocated on the first frame
s = open(root + 'specrec.c').read()
pat = re.compile(r'( *)(hDecoder->(?:time_out|fb_intermed)\[\w+\]) = \(real_t\*\)faad_malloc\(([^;]+)\);\n *memset\(\2, 0, \3\);')
s, n = pat.subn(lambda m: '%sif ((%s = (real_t*)faad_zalloc(%s)) == NULL)\n%s    return 35; /* Pico Pal: out of memory */'
                % (m.group(1), m.group(2), m.group(3), m.group(1)), s)
assert n == 6, 'specrec.c: expected 6 channel buffers, patched %d' % n
open(root + 'specrec.c', 'w').write(s)

# --- FFT
sub('cfft.c', '    cfft_info *cfft = (cfft_info*)faad_malloc(sizeof(cfft_info));\n\n    cfft->n = n;\n    cfft->work = (complex_t*)faad_malloc(n*sizeof(complex_t));\n\n#ifndef FIXED_POINT\n    cfft->tab = (complex_t*)faad_malloc(n*sizeof(complex_t));\n',
    '    cfft_info *cfft = (cfft_info*)faad_zalloc(sizeof(cfft_info));\n    if (cfft == NULL) return NULL; /* Pico Pal */\n\n    cfft->n = n;\n    cfft->work = (complex_t*)faad_malloc(n*sizeof(complex_t));\n\n#ifndef FIXED_POINT\n    cfft->tab = (complex_t*)faad_malloc(n*sizeof(complex_t));\n    if (cfft->work == NULL || cfft->tab == NULL) { cfftu(cfft); return NULL; } /* Pico Pal */\n')
sub('cfft.c', 'void cfftu(cfft_info *cfft)\n{\n', 'void cfftu(cfft_info *cfft)\n{\n    if (cfft == NULL) return; /* Pico Pal */\n')
# cffti() now calls cfftu() above its definition
sub('cfft.c', 'cfft_info *cffti(uint16_t n)\n{', 'void cfftu(cfft_info *cfft);\n\ncfft_info *cffti(uint16_t n)\n{')

# --- MDCT
sub('mdct.c', '    mdct_info *mdct = (mdct_info*)faad_malloc(sizeof(mdct_info));\n',
    '    mdct_info *mdct = (mdct_info*)faad_zalloc(sizeof(mdct_info));\n    if (mdct == NULL) return NULL; /* Pico Pal */\n')
sub('mdct.c', '    mdct->Z1 = (complex_t*)faad_malloc((N/4)*sizeof(complex_t));\n',
    '    mdct->Z1 = (complex_t*)faad_malloc((N/4)*sizeof(complex_t));\n    if (mdct->cfft == NULL || mdct->Z1 == NULL) { faad_mdct_end(mdct); return NULL; } /* Pico Pal */\n')
sub('mdct.c', '        faad_free(mdct->Z1);\n', '        if (mdct->Z1) faad_free(mdct->Z1);\n')

# --- filterbank
sub('filtbank.c', '    fb_info *fb = (fb_info*)faad_malloc(sizeof(fb_info));\n    memset(fb, 0, sizeof(fb_info));\n',
    '    fb_info *fb = (fb_info*)faad_zalloc(sizeof(fb_info));\n    if (fb == NULL) return NULL; /* Pico Pal */\n')
sub('filtbank.c', '    fb->mdct2048 = faad_mdct_init(2*frame_len);\n',
    '    fb->mdct2048 = faad_mdct_init(2*frame_len);\n'
    '    if (fb->transf_buf == NULL || fb->mdct256 == NULL || fb->mdct2048 == NULL) { filter_bank_end(fb); return NULL; } /* Pico Pal */\n')
sub('filtbank.c', '        faad_free(fb->transf_buf);\n', '        if (fb->transf_buf) faad_free(fb->transf_buf);\n')
# filter_bank_init() now calls filter_bank_end() above its definition: declared in filtbank.h already
assert 'void filter_bank_end(fb_info *fb);' in open(root + 'filtbank.h').read()

# --- decoder init: NULL filterbank / DRC
sub('decoder.c', '        hDecoder->fb = filter_bank_init(hDecoder->frameLength);\n',
    '        hDecoder->fb = filter_bank_init(hDecoder->frameLength);\n    if (hDecoder->fb == NULL) return -1; /* Pico Pal: out of memory */\n', count=2)
sub('decoder.c', '    hDecoder->drc = drc_init(REAL_CONST(1.0), REAL_CONST(1.0));\n',
    '    hDecoder->drc = drc_init(REAL_CONST(1.0), REAL_CONST(1.0));\n    if (hDecoder->drc == NULL) { faad_free(hDecoder); return NULL; } /* Pico Pal */\n')
sub('drc.c', '    drc_info *drc = (drc_info*)faad_malloc(sizeof(drc_info));\n    memset(drc, 0, sizeof(drc_info));\n',
    '    drc_info *drc = (drc_info*)faad_zalloc(sizeof(drc_info));\n    if (drc == NULL) return NULL; /* Pico Pal */\n')
print('patched allocations')
