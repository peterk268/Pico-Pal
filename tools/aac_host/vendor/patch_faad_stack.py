# Move FAAD2's large per-call stack buffers into decoder-owned heap memory.
# usage: python3 -I patch_faad_stack.py <faad2 copy root>
import sys, re
root = sys.argv[1] + '/libfaad/'

def sub(path, old, new, count=1):
    s = open(root + path).read()
    n = s.count(old)
    assert n == count, '%s: expected %d of %r, found %d' % (path, count, old, n)
    open(root + path, 'w').write(s.replace(old, new))

# --- structs: scratch owners
sub('structs.h', '    complex_t *sincos;\n#ifdef PROFILE',
    '    complex_t *sincos;\n    complex_t *Z1;          /* Pico Pal: IMDCT scratch, N/4, was a 4 KB stack array */\n#ifdef PROFILE')
sub('structs.h', '} fb_info;',
    '    real_t *transf_buf;     /* Pico Pal: 2*1024 IMDCT output, was an 8 KB stack array */\n} fb_info;')
sub('structs.h', '} NeAACDecStruct;',
    '    /* Pico Pal: per-element scratch, was ~25 KB of stack in the element decoders.\n'
    '     * Three allocations (NeAACDecOpen), so none needs a hole bigger than ~20 KB. */\n'
    '    element *scratch_el;\n'
    '    int16_t *scratch_spec;  /* [2*1024] */\n'
    '    real_t  *scratch_coef;  /* [2*1024] */\n'
    '} NeAACDecStruct;')

# --- decoder: allocate the scratch with the decoder, free it with the decoder
sub('decoder.c', '    hDecoder->drc = drc_init(REAL_CONST(1.0), REAL_CONST(1.0));\n',
    '    hDecoder->drc = drc_init(REAL_CONST(1.0), REAL_CONST(1.0));\n'
    '    /* Pico Pal: element scratch, see structs.h */\n'
    '    hDecoder->scratch_el   = (element*)faad_malloc(sizeof(element));\n'
    '    hDecoder->scratch_spec = (int16_t*)faad_malloc(2*1024*sizeof(int16_t));\n'
    '    hDecoder->scratch_coef = (real_t*)faad_malloc(2*1024*sizeof(real_t));\n'
    '    if (!hDecoder->scratch_el || !hDecoder->scratch_spec || !hDecoder->scratch_coef)\n'
    '    {\n'
    '        NeAACDecClose(hDecoder);\n'
    '        return NULL;\n'
    '    }\n')
sub('decoder.c', '    if (hDecoder) faad_free(hDecoder);\n}\n',
    '    if (hDecoder->scratch_el) faad_free(hDecoder->scratch_el);     /* Pico Pal */\n'
    '    if (hDecoder->scratch_spec) faad_free(hDecoder->scratch_spec);\n'
    '    if (hDecoder->scratch_coef) faad_free(hDecoder->scratch_coef);\n'
    '    if (hDecoder) faad_free(hDecoder);\n}\n')

# --- mdct: Z1 sized to N/4
sub('mdct.c', '    /* initialise fft */\n    mdct->cfft = cffti(N/4);',
    '    /* initialise fft */\n    mdct->cfft = cffti(N/4);\n    mdct->Z1 = (complex_t*)faad_malloc((N/4)*sizeof(complex_t));')
sub('mdct.c', '        cfftu(mdct->cfft);\n', '        cfftu(mdct->cfft);\n        faad_free(mdct->Z1);\n')
sub('mdct.c', '    ALIGN complex_t Z1[512];\n', '    complex_t *Z1 = mdct->Z1;\n', count=2)

# --- filterbank: transf_buf
sub('filtbank.c', '    fb_info *fb = (fb_info*)faad_malloc(sizeof(fb_info));\n    memset(fb, 0, sizeof(fb_info));\n',
    '    fb_info *fb = (fb_info*)faad_malloc(sizeof(fb_info));\n    memset(fb, 0, sizeof(fb_info));\n'
    '    fb->transf_buf = (real_t*)faad_malloc(2*1024*sizeof(real_t));\n')
sub('filtbank.c', '        faad_mdct_end(fb->mdct256);\n', '        faad_free(fb->transf_buf);\n        faad_mdct_end(fb->mdct256);\n')
sub('filtbank.c', '    ALIGN real_t transf_buf[2*1024] = {0};\n',
    '    real_t *transf_buf = fb->transf_buf;\n    memset(transf_buf, 0, 2*1024*sizeof(real_t));\n')

# --- specrec: spec_coef
sub('specrec.c', '    ALIGN real_t spec_coef[1024];\n', '    real_t *spec_coef = hDecoder->scratch_coef;\n')
sub('specrec.c', '    ALIGN real_t spec_coef1[1024];\n    ALIGN real_t spec_coef2[1024];\n',
    '    real_t *spec_coef1 = hDecoder->scratch_coef;\n    real_t *spec_coef2 = hDecoder->scratch_coef + 1024;\n')

# --- syntax: element + spec_data (keep the zeroing the originals did)
sub('syntax.c', '    element sce = {0};\n    ic_stream *ics = &(sce.ics1);\n    ALIGN int16_t spec_data[1024] = {0};\n',
    '    element *sce_p = hDecoder->scratch_el;\n#define sce (*sce_p)\n    ic_stream *ics = &(sce.ics1);\n'
    '    int16_t *spec_data = hDecoder->scratch_spec;\n'
    '    memset(sce_p, 0, sizeof(*sce_p));\n    memset(spec_data, 0, 1024*sizeof(int16_t));\n')
sub('syntax.c', '    retval = reconstruct_single_channel(hDecoder, ics, &sce, spec_data);\n',
    '    retval = reconstruct_single_channel(hDecoder, ics, &sce, spec_data);\n#undef sce\n')
sub('syntax.c', '    ALIGN int16_t spec_data1[1024] = {0};\n    ALIGN int16_t spec_data2[1024] = {0};\n    element cpe = {0};\n',
    '    int16_t *spec_data1 = hDecoder->scratch_spec;\n    int16_t *spec_data2 = hDecoder->scratch_spec + 1024;\n'
    '    element *cpe_p = hDecoder->scratch_el;\n#define cpe (*cpe_p)\n'
    '    memset(spec_data1, 0, 2*1024*sizeof(int16_t));\n    memset(cpe_p, 0, sizeof(*cpe_p));\n')
s = open(root + 'syntax.c').read()
a = s.index('static uint8_t channel_pair_element(NeAACDecStruct *hDecoder, bitfile *ld,\n                                    uint8_t channels')
e = s.index('\n}\n', a) + 3
s = s[:e] + '#undef cpe\n' + s[e:]
open(root + 'syntax.c', 'w').write(s)
print('patched')
