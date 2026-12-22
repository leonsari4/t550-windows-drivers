# builds the GPU drawing test command stream (freedreno a3xx sysmem path, fd3_emit_restore + fd3_emit_sysmem_prep +
# fd3_program_emit + fd3_emit_state + fd3_emit_vertex_bufs + fd_draw) and writes it as a C table with patch points
import sys, struct
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rnn
R = sys.argv[1]
r = rnn.Rnn([R + '/adreno_common.xml', R + '/adreno_pm4.xml', R + '/a3xx.xml'])
E = lambda e, v: r.enums[e][v]
U = 252                                         # regid(63, 0): unused
W, H, PITCH = 32, 32, 32 * 4
out, notes, patch = [], [], {}
ADDR = {}                                       # patch point -> (register, address field)
def pkt0(name, *vals):
    out.append(((len(vals) - 1) << 16) | r.reg(name)); notes.append('PKT0 ' + name)
    for k, v in enumerate(vals):
        if isinstance(v, str):                   # patch point: an address
            reg = [n for n, (o, el, _) in r.regs.items() if o == r.reg(name) + k][0]
            patch[v] = len(out); ADDR[v] = reg; out.append(0); notes.append('  <' + v + '> ' + reg)
        else:
            out.append(v & 0xFFFFFFFF); notes.append('  ' + name)
def pkt3(op, *vals):
    out.append(0xC0000000 | ((len(vals) - 1) << 16) | (E('adreno_pm4_type3_packets', op) << 8)); notes.append('PKT3 ' + op)
    for v in vals:
        if isinstance(v, str):
            patch[v] = len(out); ADDR[v] = 'CP_LOAD_STATE_1'; out.append(0); notes.append('  <' + v + '>')
        else:
            out.append(v & 0xFFFFFFFF); notes.append('  ' + op)
def wfi(): pkt3('CP_WAIT_FOR_IDLE', 0)
def ev(name): pkt3('CP_EVENT_WRITE', E('vgt_event_type', name))
def draw(prim, vis, count):
    pkt3('CP_DRAW_INDX', 0, E('pc_di_primtype', prim) | (E('pc_di_src_sel', 'DI_SRC_SEL_AUTO_INDEX') << 6) |
         (E('pc_di_vis_cull_mode', vis) << 9) | (1 << 14), count)    # INDEX_SIZE_IGN = 0, instances 0
V = r.val
f = lambda x: struct.unpack('<I', struct.pack('<f', x))[0]
PVT = lambda s: 'SP_%s_PVT_MEM_PARAM_REG' % s if 'SP_%s_PVT_MEM_PARAM_REG' % s in r.regs else 'SP_%s_PVT_MEM_PARAM' % s
# texture words live in their own xml domains, not in the register list
import xml.etree.ElementTree as _ET0
_A3 = _ET0.parse(R + '/a3xx.xml').getroot()
def tex(dom, word, **kw):
    d = [x for x in _A3.iter(rnn.NS + 'domain') if x.get('name') == dom][0]
    reg = [x for x in d.iter(rnn.NS + 'reg32') if x.get('name') == str(word)][0]
    flds = {b.get('name'): b for b in reg.iter(rnn.NS + 'bitfield')}
    loc = {e.get('name'): {v.get('name'): int(v.get('value'), 0) for v in e.iter(rnn.NS + 'value')} for e in _A3.iter(rnn.NS + 'enum')}
    w = 0
    for k, v in kw.items():
        b = flds[k]
        lo, hi = (int(b.get('pos')),) * 2 if b.get('pos') else (int(b.get('low')), int(b.get('high')))
        if isinstance(v, str):
            v = loc[b.get('type')][v] if b.get('type') in loc else r.enums[b.get('type')][v]
        assert 0 <= v < 1 << (hi - lo + 1), (dom, word, k, v)
        w |= v << lo
    return w
TW, TH, TPITCH = 16, 16, 128
COUNT = True                                    # performance counters around the draw (test pictures only)
def build(VSN, FSN, tse, VB=None):
    global out, notes, patch, ADDR, CTR_REGS
    out, notes, patch, ADDR = [], [], {}, {}
    VS_LEN, VS_REGS, VS_POS, VS_IN, VS_VAR = VSDEF[VSN][1:]   # instrlen, full registers used, position out, input in, varying
    FS_LEN, NVAR, SAMP = FSDEF[FSN][1:]                 # instrlen (units of 4), varying components read, sampler filter or None
    IJ = 0 if NVAR else U                               # r0.xy = i, j (SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL)
    # ---- fd3_emit_restore
    wfi()
    pkt3('CP_INVALIDATE_STATE', 0x7FFF)
    pkt0('PC_VERTEX_REUSE_BLOCK_CNTL', 0xB)
    pkt0('GRAS_SC_CONTROL', V('GRAS_SC_CONTROL', RENDER_MODE='RB_RENDERING_PASS', MSAA_SAMPLES='MSAA_ONE', RASTER_MODE=0))
    pkt0('RB_MSAA_CONTROL', V('RB_MSAA_CONTROL', DISABLE=1, SAMPLES='MSAA_ONE', SAMPLE_MASK=0xFFFF), 0)
    pkt0('GRAS_CL_GB_CLIP_ADJ', 0)
    pkt0('GRAS_TSE_DEBUG_ECO', 1)
    VERT_TEX_OFF, FRAG_TEX_OFF, BASETABLE_SZ = 0, 16, 14       # fd3_texture.h
    pkt0('TPL1_TP_VS_TEX_OFFSET', V('TPL1_TP_VS_TEX_OFFSET', SAMPLEROFFSET=VERT_TEX_OFF, MEMOBJOFFSET=VERT_TEX_OFF, BASETABLEPTR=BASETABLE_SZ * VERT_TEX_OFF))
    pkt0('TPL1_TP_FS_TEX_OFFSET', V('TPL1_TP_FS_TEX_OFFSET', SAMPLEROFFSET=FRAG_TEX_OFF, MEMOBJOFFSET=FRAG_TEX_OFF, BASETABLEPTR=BASETABLE_SZ * FRAG_TEX_OFF))
    pkt0('VPC_VARY_CYLWRAP_ENABLE_0', 0, 0)
    pkt0('UNKNOWN_0E43', 1)
    pkt0('UNKNOWN_0F03', 1)
    pkt0('SP_MODE_CONTROL', V('SP_MODE_CONTROL', UNK0=1, CONSTANT_DEMOTION_ENABLE=1)) if 'SP_MODE_CONTROL' in r.regs else None
    pkt0('UNKNOWN_0C3D', 1)
    pkt0('HLSQ_PERFCOUNTER0_SELECT', 0)
    pkt0('HLSQ_CONST_VSPRESV_RANGE_REG', 0, 0)
    wfi()                                                       # fd3_emit_cache_flush
    pkt0('UCHE_CACHE_INVALIDATE0_REG', V('UCHE_CACHE_INVALIDATE0_REG', ADDR=0),
         V('UCHE_CACHE_INVALIDATE1_REG', ADDR=0, OPCODE='INVALIDATE', ENTIRE_CACHE=1))
    pkt0('GRAS_CL_CLIP_CNTL', 0)
    pkt0('GRAS_SU_POINT_MINMAX', 0xFFC00010, 0x00000008)
    pkt0('PC_RESTART_INDEX', 0xFFFFFFFF)
    pkt0('RB_WINDOW_OFFSET', V('RB_WINDOW_OFFSET', X=0, Y=0))
    pkt0('RB_BLEND_RED', V('RB_BLEND_RED', UINT=0, FLOAT=0.0), V('RB_BLEND_GREEN', UINT=0, FLOAT=0.0),
         V('RB_BLEND_BLUE', UINT=0, FLOAT=0.0), V('RB_BLEND_ALPHA', UINT=0xFF, FLOAT=1.0))
    for i in range(6):
        pkt0('GRAS_CL_USER_PLANE0_X'.replace('0', str(i), 1), 0, 0, 0, 0)
    pkt0('PC_VSTREAM_CONTROL', 0)
    ev('CACHE_FLUSH')
    draw('DI_PT_POINTLIST', 'IGNORE_VISIBILITY', 0)            # a3xx patch level 0: dummy draw (is_a3xx_p0)
    pkt3('CP_NOP', 0, 0, 0, 0)
    wfi()
    # ---- fd3_emit_sysmem_prep
    pkt0('RB_FRAME_BUFFER_DIMENSION', V('RB_FRAME_BUFFER_DIMENSION', WIDTH=W, HEIGHT=H))
    for i in range(4):
        if i == 0:
            pkt0('RB_MRT0_BUF_INFO', V('RB_MRT0_BUF_INFO', COLOR_FORMAT='RB_R8G8B8A8_UNORM', COLOR_TILE_MODE='LINEAR',
                                        COLOR_BUF_PITCH=PITCH, COLOR_SWAP='WZYX'), 'TARGET')
            pkt0('SP_FS_IMAGE_OUTPUT0_REG', V('SP_FS_IMAGE_OUTPUT0_REG', MRTFORMAT='RB_R8G8B8A8_UNORM'))
        else:
            pkt0('RB_MRT%d_BUF_INFO' % i, V('RB_MRT%d_BUF_INFO' % i, COLOR_SWAP='WZYX'), 0)
            pkt0('SP_FS_IMAGE_OUTPUT%d_REG' % i, 0)
    pkt0('RB_WINDOW_OFFSET', V('RB_WINDOW_OFFSET', X=0, Y=0))
    pkt0('GRAS_SC_SCREEN_SCISSOR_TL', V('GRAS_SC_SCREEN_SCISSOR_TL', X=0, Y=0), V('GRAS_SC_SCREEN_SCISSOR_BR', X=W - 1, Y=H - 1))
    pkt0('RB_MODE_CONTROL', V('RB_MODE_CONTROL', RENDER_MODE='RB_RENDERING_PASS', GMEM_BYPASS=1, MARB_CACHE_SPLIT_MODE=1, MRT=0))
    # ---- fd3_emit_state (default gallium state: no depth, no stencil, no blend, no cull, front_ccw = 0)
    pkt0('RB_MSAA_CONTROL', V('RB_MSAA_CONTROL', DISABLE=1, SAMPLES='MSAA_ONE', SAMPLE_MASK=0xFFFF))
    pkt0('RB_RENDER_CONTROL', V('RB_RENDER_CONTROL', BIN_WIDTH=W))
    pkt0('RB_ALPHA_REF', 0)
    pkt0('RB_STENCIL_CONTROL', 0)
    pkt0('RB_STENCILREFMASK', 0, 0)
    pkt0('RB_DEPTH_CONTROL', V('RB_DEPTH_CONTROL', ZFUNC='FUNC_NEVER'))
    pkt0('GRAS_SU_MODE_CONTROL', V('GRAS_SU_MODE_CONTROL', LINEHALFWIDTH=0.5, FRONT_CW=1))
    # GRAS_SU_POINT_MINMAX / SIZE: left as fd3_emit_restore set them (points are not drawn)
    pkt0('GRAS_SU_POLY_OFFSET_SCALE', 0, 0)
    pkt0('GRAS_CL_CLIP_CNTL', V('GRAS_CL_CLIP_CNTL', IJ_PERSP_CENTER=1) if NVAR else 0)
    pkt0('PC_PRIM_VTX_CNTL', V('PC_PRIM_VTX_CNTL', STRIDE_IN_VPC=max(2, (NVAR + 3) // 4) if NVAR else 0, POLYMODE_FRONT_PTYPE='PC_DRAW_TRIANGLES',
                                POLYMODE_BACK_PTYPE='PC_DRAW_TRIANGLES', PROVOKING_VTX_LAST=1))
    pkt0('GRAS_SC_WINDOW_SCISSOR_TL', V('GRAS_SC_WINDOW_SCISSOR_TL', X=0, Y=0), V('GRAS_SC_WINDOW_SCISSOR_BR', X=W - 1, Y=H - 1))
    wfi()
    pkt0('GRAS_CL_VPORT_XOFFSET', f(W / 2 - 0.5), f(W / 2), f(H / 2 - 0.5), f(H / 2), f(0.0), f(1.0))
    pkt0('RB_Z_CLAMP_MIN', 0, 0xFFFFFF)
    # ---- fd3_program_emit: VS = "end" (position arrives in r0 and leaves from r0), FS = four movs of constants into r0
    pkt0('HLSQ_CONTROL_0_REG',
         V('HLSQ_CONTROL_0_REG', FSTHREADSIZE='FOUR_QUADS', FSSUPERTHREADENABLE=1, CONSTMODE=0, SPSHADERRESTART=1, SPCONSTFULLUPDATE=1),
         V('HLSQ_CONTROL_1_REG', VSTHREADSIZE='TWO_QUADS', VSSUPERTHREADENABLE=1, FRAGCOORDXYREGID=U, FRAGCOORDZWREGID=U),
         V('HLSQ_CONTROL_2_REG', PRIMALLOCTHRESHOLD=31, FACENESSREGID=U),
         V('HLSQ_CONTROL_3_REG', IJPERSPCENTERREGID=IJ, IJNONPERSPCENTERREGID=U, IJPERSPCENTROIDREGID=U, IJNONPERSPCENTROIDREGID=U),
         V('HLSQ_VS_CONTROL_REG', CONSTLENGTH=0, CONSTSTARTOFFSET=0, INSTRLENGTH=VS_LEN),
         V('HLSQ_FS_CONTROL_REG', CONSTLENGTH=0, CONSTSTARTOFFSET=128, INSTRLENGTH=FS_LEN))
    pkt0('SP_SP_CTRL_REG', V('SP_SP_CTRL_REG', CONSTMODE=0, SLEEPMODE=1, L0MODE=0))
    pkt0('SP_VS_LENGTH_REG', V('SP_VS_LENGTH_REG', SHADERLENGTH=VS_LEN))
    pkt0('SP_VS_CTRL_REG0',
         V('SP_VS_CTRL_REG0', THREADMODE='MULTI', INSTRBUFFERMODE='BUFFER', HALFREGFOOTPRINT=0, FULLREGFOOTPRINT=VS_REGS,
           THREADSIZE='TWO_QUADS', SUPERTHREADMODE=1, LENGTH=VS_LEN),
         V('SP_VS_CTRL_REG1', CONSTLENGTH=0, INITIALOUTSTANDING=4, CONSTMAXID=0),
         V('SP_VS_PARAM_REG', POSREGID=VS_POS, PSIZEREGID=U, TOTALVSOUTVAR=1 if NVAR else 0))      # fp->varying_in
    if NVAR:                                            # ir3_link_shaders: one varying, compmask as ij reads it, inloc 0
        pkt0('SP_VS_OUT0_REG', V('SP_VS_OUT0_REG', A_REGID=VS_VAR, A_COMPMASK=(1 << NVAR) - 1, B_REGID=0, B_COMPMASK=0))
        pkt0('SP_VS_VPC_DST0_REG', V('SP_VS_VPC_DST0_REG', OUTLOC0=8, OUTLOC1=8, OUTLOC2=8, OUTLOC3=8))
    pkt0('SP_VS_OBJ_OFFSET_REG', V('SP_VS_OBJ_OFFSET_REG', CONSTOBJECTOFFSET=0, SHADEROBJOFFSET=0), VSN)
    pkt0(PVT('VS'), 0, 0, 0)
    pkt0('SP_FS_LENGTH_REG', V('SP_FS_LENGTH_REG', SHADERLENGTH=FS_LEN))
    pkt0('SP_FS_CTRL_REG0',
         V('SP_FS_CTRL_REG0', THREADMODE='MULTI', INSTRBUFFERMODE='BUFFER', HALFREGFOOTPRINT=0, FULLREGFOOTPRINT=1,
           INOUTREGOVERLAP=1, THREADSIZE='FOUR_QUADS', SUPERTHREADMODE=1, PIXLODENABLE=1 if SAMP else 0, LENGTH=FS_LEN),
         V('SP_FS_CTRL_REG1', CONSTLENGTH=0, INITIALOUTSTANDING=2 if NVAR else 0, CONSTMAXID=0, HALFPRECVAROFFSET=63))
    pkt0('SP_FS_OBJ_OFFSET_REG', V('SP_FS_OBJ_OFFSET_REG', CONSTOBJECTOFFSET=128, SHADEROBJOFFSET=128 - FS_LEN), FSN)
    pkt0(PVT('FS'), 0, 0, 0)
    pkt0('SP_FS_OUTPUT_REG', V('SP_FS_OUTPUT_REG', DEPTH_REGID=U, MRT=0))
    pkt0('SP_FS_MRT0_REG', V('SP_FS_MRT0_REG', REGID=0), V('SP_FS_MRT0_REG', REGID=U), V('SP_FS_MRT0_REG', REGID=U), V('SP_FS_MRT0_REG', REGID=U))
    pkt0('VPC_ATTR', V('VPC_ATTR', TOTALATTR=NVAR, THRDASSIGN=1, LMSIZE=1), V('VPC_PACK', NUMFPNONPOSVAR=NVAR, NUMNONPOSVSVAR=NVAR))
    pkt0('VPC_VARYING_INTERP0_MODE', 0, 0, 0, 0)
    pkt0('VPC_VARYING_PS_REPL0_MODE', 0, 0, 0, 0)
    pkt0('SP_FS_FLAT_SHAD_MODE_REG_0', 0, 0)
    def load(sb, units, name):
        pkt3('CP_LOAD_STATE', (E('adreno_state_src', 'SS_INDIRECT') << 16) | (E('adreno_state_block', sb) << 19) | (units << 22),
             name + '_LOAD')
    load('SB_VERT_SHADER', VS_LEN, VSN)
    pkt0('VFD_PERFCOUNTER0_SELECT', 0)
    load('SB_FRAG_SHADER', FS_LEN, FSN)
    pkt0('VFD_PERFCOUNTER0_SELECT', 0)
    ev('HLSQ_FLUSH')
    pkt0('RB_MRT0_CONTROL', V('RB_MRT0_CONTROL', ROP_CODE='ROP_COPY', COMPONENT_ENABLE=0xF))
    pkt0('RB_MRT0_BLEND_CONTROL', V('RB_MRT0_BLEND_CONTROL', RGB_SRC_FACTOR='FACTOR_ONE', RGB_BLEND_OPCODE='BLEND_DST_PLUS_SRC',
         RGB_DEST_FACTOR='FACTOR_ZERO', ALPHA_SRC_FACTOR='FACTOR_ONE', ALPHA_BLEND_OPCODE='BLEND_DST_PLUS_SRC',
         ALPHA_DEST_FACTOR='FACTOR_ZERO', CLAMP_ENABLE=1))
    for i in range(1, 4):
        pkt0('RB_MRT%d_CONTROL' % i, 0)
        pkt0('RB_MRT%d_BLEND_CONTROL' % i, 0)
    # ---- emit_textures: sampler, texture, base addresses of its mip levels, all inline
    if SAMP:
        def direct(sb, ty, off, units, *vals):
            pkt3('CP_LOAD_STATE', off | (E('adreno_state_src', 'SS_DIRECT') << 16) | (E('adreno_state_block', sb) << 19) | (units << 22),
                 E('adreno_state_type', ty), *vals)
        direct('SB_FRAG_TEX', 'ST_SHADER', FRAG_TEX_OFF, 1,
               tex('A3XX_TEX_SAMP', 0, XY_MAG=SAMP, XY_MIN=SAMP, WRAP_S='A3XX_TEX_CLAMP_TO_EDGE', WRAP_T='A3XX_TEX_CLAMP_TO_EDGE',
                   WRAP_R='A3XX_TEX_CLAMP_TO_EDGE', CUBEMAPSEAMLESSFILTOFF=1),
               tex('A3XX_TEX_SAMP', 1, LOD_BIAS=0, MIN_LOD=0, MAX_LOD=8)        # 0.125 x 64: no mip levels (fd3_sampler_state_create)
              )
        direct('SB_FRAG_TEX', 'ST_CONSTANTS', FRAG_TEX_OFF, 1,
               tex('A3XX_TEX_CONST', 0, TILE_MODE='LINEAR', SWIZ_X='A3XX_TEX_X', SWIZ_Y='A3XX_TEX_Y', SWIZ_Z='A3XX_TEX_Z',
                   SWIZ_W='A3XX_TEX_W', MIPLVLS=0, FMT='TFMT_8_8_8_8_UNORM', TYPE='A3XX_TEX_2D'),
               tex('A3XX_TEX_CONST', 1, WIDTH=TW, HEIGHT=TH, PITCHALIGN=3),     # 32 pixels x 4 = 128 bytes: log2 - 4
               tex('A3XX_TEX_CONST', 2, INDX=0, PITCH=TPITCH), 0)
        direct('SB_FRAG_MIPADDR', 'ST_CONSTANTS', BASETABLE_SZ * FRAG_TEX_OFF, BASETABLE_SZ, 'TEX', *([0] * (BASETABLE_SZ - 1)))
        ADDR['TEX'] = 'INLINE'                                  # a plain address in the packet (OUT_RELOC, shift 0)
    # ---- fd3_emit_vertex_bufs: one float4 position per vertex, 16 bytes apart
    pkt0('VFD_FETCH0_INSTR_0', V('VFD_FETCH0_INSTR_0', FETCHSIZE=15, BUFSTRIDE=16, SWITCHNEXT=0, INDEXCODE=0, STEPRATE=1), VB or ('VBT' if VS_VAR is not None else 'VBO'))
    pkt0('VFD_DECODE_INSTR0' if 'VFD_DECODE_INSTR0' in r.regs else [k for k in r.regs if k.startswith('VFD_DECODE')][0],
         V([k for k in r.regs if k.startswith('VFD_DECODE')][0], CONSTFILL=1, WRITEMASK=0xF, FORMAT='VFMT_32_32_32_32_FLOAT',
           SWAP='WZYX', REGID=VS_IN, SHIFTCNT=16, LASTCOMPVALID=1))
    pkt0('VFD_CONTROL_0', V('VFD_CONTROL_0', TOTALATTRTOVS=4, PACKETSIZE=2, STRMDECINSTRCNT=1, STRMFETCHINSTRCNT=1),
         V('VFD_CONTROL_1', MAXSTORAGE=1, REGID4VTX=U, REGID4INST=U))
    pkt0('VFD_VS_THREADING_THRESHOLD', V('VFD_VS_THREADING_THRESHOLD', REGID_THRESHOLD=15, REGID_VTXCNT=U))
    # ---- draw_impl + fd_draw: two triangles
    pkt0('PC_VERTEX_REUSE_BLOCK_CNTL', 0xB)
    pkt0('VFD_INDEX_MIN', 0, 5, 0, 0)
    pkt0('PC_RESTART_INDEX', 0xFFFFFFFF)
    draw('DI_PT_POINTLIST', 'USE_VISIBILITY', 0)              # dummy draw, as fd_draw on patch level 0
    pkt0('HLSQ_CONST_VSPRESV_RANGE_REG', 0)
    # diagnostics (not freedreno): count what each stage of the pipeline does in this draw
    CTR = [('PC', 0, 'a3xx_pc_perfcounter_select', 'PC_PCPERF_VERTICES_TO_VFD', 'vertices in'),
           ('PC', 1, 'a3xx_pc_perfcounter_select', 'PC_PCPERF_PRIMITIVES_PC_VPC', 'triangles to VPC'),
           ('PC', 2, 'a3xx_pc_perfcounter_select', 'PC_PCPERF_PRIMITIVES_KILLED_BY_VS', 'killed by VS'),
           ('PC', 3, 'a3xx_pc_perfcounter_select', 'PC_PCPERF_PRIMITIVES_VISIBLE_BY_VS', 'visible by VS'),
           ('VFD', 0, 'a3xx_vfd_perfcounter_select', 'VFD_PERF_FETCH_INSTRUCTIONS', 'fetches'),
           ('VFD', 1, 'a3xx_vfd_perfcounter_select', 'VFD_PERF_UCHE_BYTE_FETCHED', 'bytes fetched'),
           ('HLSQ', 0, 'a3xx_hlsq_perfcounter_select', 'HLSQ_PERF_VERTICES', 'VS vertices'),
           ('HLSQ', 1, 'a3xx_hlsq_perfcounter_select', 'HLSQ_PERF_SP_VS_INSTRUCTIONS', 'VS instr loads'),
           ('HLSQ', 2, 'a3xx_hlsq_perfcounter_select', 'HLSQ_PERF_QUADS', 'FS quads'),
           ('HLSQ', 3, 'a3xx_hlsq_perfcounter_select', 'HLSQ_PERF_PIXELS', 'FS pixels'),
           ('HLSQ', 4, 'a3xx_hlsq_perfcounter_select', 'HLSQ_PERF_SP_FS_INSTRUCTIONS', 'FS instr loads'),
           ('HLSQ', 5, 'a3xx_hlsq_perfcounter_select', 'HLSQ_PERF_FS16_THREADS', 'FS threads'),
           ('TSE', 0, 'a3xx_gras_tse_perfcounter_select', tse[0][0], tse[0][1]),
           ('TSE', 1, 'a3xx_gras_tse_perfcounter_select', tse[1][0], tse[1][1]),
           ('RAS', 0, 'a3xx_gras_ras_perfcounter_select', 'GRAS_RASPERF_4X4_TILES', '4x4 tiles'),
           ('RB', 0, 'a3xx_rb_perfcounter_select', 'RB_RBPERF_SP_RB_QUAD', 'quads to RB'),
           ('RB', 1, 'a3xx_rb_perfcounter_select', 'RB_RBPERF_RB_MARB_DATA', 'RB data out')]
    SEL = {'PC': 'PC_PERFCOUNTER%d_SELECT', 'VFD': 'VFD_PERFCOUNTER%d_SELECT', 'HLSQ': 'HLSQ_PERFCOUNTER%d_SELECT',
           'TSE': 'GRAS_PERFCOUNTER%d_SELECT', 'RB': 'RB_PERFCOUNTER%d_SELECT'}
    for blk, i, en, val, _ in CTR if COUNT else []:
        if blk == 'RAS':
            reg = 'GRAS_PERFCOUNTER%d_SELECT' % (2 + i)
        else:
            reg = SEL[blk] % i
        assert r.regs[reg][1].get('type') == en, (reg, r.regs[reg][1].get('type'), en)
        pkt0(reg, E(en, val))
    CTR_REGS = [(r.reg('RBBM_PERFCTR_%s_%d_LO' % (blk, i)), name) for blk, i, _, _, name in CTR]
    draw('DI_PT_TRILIST', 'IGNORE_VISIBILITY', 6)
    # ---- end of the batch: flush the render back-end to memory
    ev('CACHE_FLUSH')
    wfi()
    return out, notes, patch, ADDR, CTR_REGS

# shaders (64-bit instructions as low, high dwords)
def mov_imm(dst, val):
    return [f(val), 0x20444000 | dst]           # mov.f32f32 r(dst), (val)   (disasm.c: 20444000_3f800000)
def mov_reg(dst, src):
    return [src, 0x20044000 | dst]              # mov.f32f32 r(dst), r(src): same fields, bits 53-54 = 00 (gpr source)
END, NOP = [0, 0x03000000], [0, 0]
def pad(code):                                  # 7 NOPs after the code, as 1.0.22-1.0.25 (ir3 needs >= 4 and whole units)
    n = len(code) // 2
    units = (n + 3) // 4
    assert units * 4 <= n + 7
    return code + NOP * 7, units
def bary(dst, loc, ei=0):                       # bary.f (ei)?r(dst), loc, r0.x   (disasm.c: 47308802_00002000 has (nop1) = bit 43)
    return [0x2000 | loc, 0x47300000 | (0x8000 if ei else 0) | dst]
SAM = [0x00000001, 0xa0c01f00]                  # sam (f32)(xyzw)r0.x, REG, s#0, t#0 with REG = r0.x  (disasm.c: a0c01f04_0cc00005)
SAM_ZW = [0x00000001 | (2 << 1), 0xa0c01f00]    # the same from r0.zw
SYEND = [0, 0x13000000]                         # (sy)end: wait for the texture result
# vertex shaders: name -> (code, highest full register used, position regid, input regid, varying regid); regid = 4n + c
_vs = {
    'VS':  (END, 0, 0, 0, None),                                                # position = input, in r0
    'VST': (mov_reg(4, 0) + mov_reg(5, 1) + mov_imm(6, 0.0) + mov_imm(7, 1.0) + END, 1, 4, 0, 2),   # x y in; u v = r0.zw
}
VSDEF = {}                                      # name -> (words, instrlen, FULLREGFOOTPRINT, POSREGID, decode REGID, varying)
for k, (code, top, pos, inp, var) in _vs.items():
    words, units = pad(code)
    assert pos // 4 <= top and inp // 4 <= top
    VSDEF[k] = (words, units, top + 1, pos, inp, var)
# pixel shaders: name -> (words, instrlen, varying components, filter).  ALU to ALU 3, ALU to sam 6 instructions apart (ir3_delay.c)
RED = mov_imm(0, 1.0) + mov_imm(1, 0.0) + mov_imm(2, 0.0) + mov_imm(3, 1.0) + END
UV = bary(2, 0) + bary(3, 1, ei=1)
KX, KY = 8, 4                                   # texel read by the fixed-coordinate shader
_fs = {
    'FS':  (RED, 0, None),
    'FSV': (UV + NOP * 3 + mov_reg(0, 2) + mov_reg(1, 3) + mov_imm(2, 0.0) + mov_imm(3, 1.0) + END, 2, None),    # colour = u, v, 0, 1
    'FST': (UV + NOP * 6 + SAM_ZW + SYEND, 2, 'A3XX_TEX_NEAREST'),
    'FSK': (mov_imm(2, (KX + 0.5) / TW) + mov_imm(3, (KY + 0.5) / TH) + NOP * 6 + SAM_ZW + SYEND, 0, 'A3XX_TEX_NEAREST'),
    'FSB': (mov_imm(0, 0.2) + mov_imm(1, 0.4) + mov_imm(2, 0.6) + mov_imm(3, 1.0) + END, 0, None),      # full-size fill
    'FSL': (UV + NOP * 6 + SAM_ZW + SYEND, 2, 'A3XX_TEX_LINEAR'),
}
FSDEF = {k: pad(c) + (n, s) for k, (c, n, s) in _fs.items()}
assert FSDEF['FS'][1] == 2 and VSDEF['VS'][0] == END + NOP * 7
quad = [(-0.5, -0.5), (0.5, -0.5), (-0.5, 0.5), (0.5, -0.5), (0.5, 0.5), (-0.5, 0.5)]
vbo = sum(([f(x), f(y), f(0.0), f(1.0)] for x, y in quad), [])
vbt = sum(([f(x), f(y), f(x + 0.5), f(y + 0.5)] for x, y in quad), [])           # x y u v
vbb = sum(([f(2 * x), f(2 * y), f(x + 0.5), f(y + 0.5)] for x, y in quad), [])   # the whole target, u v 0..1
texel = lambda x, y: 0xFF000000 | (((x * 16 + y) ^ 0x5A) << 16) | ((y * 11 + 5) << 8) | (x * 13 + 7)
pic = [texel(x, y) if x < TW else 0xDEADBEEF for y in range(TH) for x in range(TPITCH // 4)]     # beyond the width: must never show
assert len({texel(x, y) for x in range(TW) for y in range(TH)}) == TW * TH
st = r.enums['adreno_state_type']['ST_SHADER']
# where things lie, from the start of the drawing area (bytes); every piece is copied in and checked afterwards
OFF = {'VS': 0x000, 'VST': 0x080, 'FS': 0x100, 'VBO': 0x200, 'VBT': 0x280, 'FSV': 0x300, 'FST': 0x400, 'FSK': 0x500, 'FSL': 0x600, 'FSB': 0x700, 'VBB': 0x780, 'VBD': 0x800,
       'TARGET': 0x1000, 'TEX': 0x2000}
PIECES = [(k, VSDEF[k][0]) for k in VSDEF] + [(k, FSDEF[k][0]) for k in FSDEF] + [('VBO', vbo), ('VBT', vbt), ('VBB', vbb), ('VBD', vbb), ('TEX', pic)]
_sp = sorted([(OFF[k], OFF[k] + len(w) * 4, k) for k, w in PIECES] + [(OFF['TARGET'], OFF['TARGET'] + H * PITCH, 'TARGET')])
assert all(a[1] <= b[0] for a, b in zip(_sp, _sp[1:])), _sp
# how each address goes into its register: right shift = shr - low of its address field (no field = the plain address).
# Second, independent source: the shift freedreno's OUT_RELOC uses for the same register (fd3_gmem.c emit_mrt: -1,
# fd3_program.c OBJ_START / CP_LOAD_STATE: 0, fd3_emit.c VFD_FETCH: 0).  Both must agree, or nothing is generated.
MESA_SHIFT = {'TARGET': -1, 'VBB': 0, 'VBD': 0, 'VBO': 0, 'VBT': 0, 'TEX': 0}
for k in list(VSDEF) + list(FSDEF):
    MESA_SHIFT[k] = MESA_SHIFT[k + '_LOAD'] = 0       # SP_VS_OBJ_START / CP_LOAD_STATE: plain address, as VS
import xml.etree.ElementTree as _ET
def ET_all(tag):
    return list(_ET.parse(R + '/adreno_pm4.xml').getroot().iter(rnn.NS + tag))
def addr_shr(reg):
    if reg == 'INLINE':
        return 0
    if reg == 'CP_LOAD_STATE_1':
        fld = [b for d in ET_all('domain') if d.get('name') == 'CP_LOAD_STATE' for x in d if x.get('name') == '1'
               for b in x if b.get('name') == 'EXT_SRC_ADDR'][0]
        return int(fld.get('shr', '0')) - int(fld.get('low'))
    fs_ = r.fields(r.regs[reg][1])
    if not fs_:
        return 0
    assert len(fs_) == 1, (reg, list(fs_))
    fld = list(fs_.values())[0]
    return int(fld.get('shr', '0')) - int(fld.get('low'))
# the variants of part 4d: the same square; two rasterizer counters each name its reasons for dropping a triangle
I_ = ('GRAS_TSEPERF_INPUT_PRIM', 'raster in'); O_ = ('GRAS_TSEPERF_OUTPUT_VISIBLE_PRIM', 'raster visible')
RJ = ('GRAS_TSEPERF_TRIVAL_REJ_PRIM', 'outside view'); ZA = ('GRAS_TSEPERF_ZERO_AREA_PRIM', 'zero area')
# component order of the float4 corners: fd3_format.c VT(R32G32B32A32_FLOAT, ..., WZYX) through fd3_pipe2swap
unorm = lambda v: int(v * 255 + 0.5)
SQ = [(x, y) for y in range(16) for x in range(16)]
# name, vertex shader, pixel shader, expected 16 x 16 picture, allowed difference per colour channel
VARIANTS = [
    ('red square', 'VS', 'FS', [0xFF0000FF for x, y in SQ], 0),
    ('coordinates as colour', 'VST', 'FSV', [0xFF000000 | unorm((y + 0.5) / 16) << 8 | unorm((x + 0.5) / 16) for x, y in SQ], 1),
    ('picture', 'VST', 'FST', [texel(x, y) for x, y in SQ], 0),
    ('one spot of the picture', 'VS', 'FSK', [texel(KX, KY) for x, y in SQ], 0),
    ('picture, smooth filter', 'VST', 'FSL', [texel(x, y) for x, y in SQ], 2),
]
built = []
for name, vsn, fsn, want, tol in VARIANTS:
    o_, n_, p_, a_, c_ = build(vsn, fsn, [I_, O_])
    pl = []
    for k, idx in p_.items():
        shr = addr_shr(a_[k])
        if shr != -MESA_SHIFT[k]:
            sys.exit('address encoding of %s (%s): xml says >> %d, freedreno says >> %d' % (k, a_[k], shr, -MESA_SHIFT[k]))
        pl.append((idx, OFF[k.replace('_LOAD', '')], shr, st if k.endswith('_LOAD') else 0, k))
    built.append((name, list(o_), list(n_), pl, list(c_), want, tol))
# full-size drawings: same command stream, 1024 x 768 target and texture in their own memory (driver: GpuBig)
BW, BH, BPITCH = 1024, 768, 4096
W, H, PITCH, TW, TH, TPITCH = BW, BH, BPITCH, BW, BH, BPITCH
AT_DST, AT_SRC = 0xFFFF, 0xFFFE                 # DRAW_PATCH.Offset: the big target / the big source instead of the drawing area
big = []
SW, SH, SPITCH = 768, 1024, 3072                # the tablet's screen (gt510wifi.dsc PcdMipiFrameBuffer*)
for name, vsn, fsn, vb in [('fill the screen', 'VST', 'FSB', 'VBB'), ('copy a screen', 'VST', 'FST', 'VBB'),
                           ('screen copy', 'VST', 'FST', 'VBB'), ('screen quad', 'VST', 'FSL', 'VBD')]:
    if name.startswith('screen'):
        W, H, PITCH, TW, TH, TPITCH = SW, SH, SPITCH, SW, SH, SPITCH
    o_, n_, p_, a_, c_ = build(vsn, fsn, [I_, O_], vb)
    pl = []
    for k, idx in p_.items():
        shr = addr_shr(a_[k])
        assert shr == -MESA_SHIFT[k], k
        pl.append((idx, {'TARGET': AT_DST, 'TEX': AT_SRC}.get(k, OFF.get(k.replace('_LOAD', ''))), shr, st if k.endswith('_LOAD') else 0, k))
    big.append((name, list(o_), list(n_), pl))
W, H, PITCH, TW, TH, TPITCH = 32, 32, 128, 16, 16, 128
with open(sys.argv[2], 'w') as o:
    o.write('/* generated by tools/gpu/gen.py from freedreno\'s a3xx.xml / adreno_pm4.xml (Mesa, MIT licence); do not edit by hand */\n')
    o.write('#define DRAW_W %d\n#define DRAW_H %d\n#define DRAW_PITCH %d\n' % (W, H, PITCH))
    for k, v in OFF.items():
        o.write('#define DRAW_%s_OFF 0x%X\n' % (k, v))
    o.write('typedef struct { USHORT Index; USHORT Offset; UCHAR Shr; UCHAR Or; } DRAW_PATCH;  /* word = ((base + Offset) >> Shr) | Or */\n')
    o.write('typedef struct { USHORT Reg; const CHAR *Name; } DRAW_CTR;\n')
    def tab(n, a, cm=None):
        o.write('static const ULONG %s[%d] = {\n' % (n, len(a)))
        for i, x in enumerate(a):
            o.write('    0x%08X,%s\n' % (x, ('  /* %s */' % cm[i]) if cm else ''))
        o.write('};\n')
    for v, (name, o_, n_, pl, c_, want, tol) in enumerate(built):
        tab('s_DrawCmd%d' % v, o_, n_)
        tab('s_DrawWant%d' % v, want)
        o.write('static const DRAW_PATCH s_DrawPatch%d[%d] = {\n' % (v, len(pl)))
        for idx, off, shr, orv, k in pl:
            o.write('    {%d, 0x%X, %d, %d},  /* %s */\n' % (idx, off, shr, orv, k))
        o.write('};\nstatic const DRAW_CTR s_DrawCtr%d[%d] = {\n' % (v, len(c_)))
        for reg, cn in c_:
            o.write('    {0x%03X, "%s"},\n' % (reg, cn))
        o.write('};\n')
    o.write('#define DRAW_CTRS %d\n#define DRAW_VARIANTS %d\n' % (len(built[0][4]), len(built)))
    assert all(len(b[4]) == len(built[0][4]) for b in built)
    o.write('static const struct { const ULONG *Cmd; ULONG Len; const DRAW_PATCH *Patch; ULONG NPatch; const DRAW_CTR *Ctr; const CHAR *Name; const ULONG *Want; ULONG Tol; } s_DrawVar[%d] = {\n' % len(built))
    for v, (name, o_, n_, pl, c_, want, tol) in enumerate(built):
        o.write('    {s_DrawCmd%d, %d, s_DrawPatch%d, %d, s_DrawCtr%d, "%s", s_DrawWant%d, %d},\n' % (v, len(o_), v, len(pl), v, name, v, tol))
    o.write('};\n')
    for k, w in PIECES:
        tab('s_Draw_%s' % k, w)
    o.write('static const struct { USHORT Offset; USHORT Words; const ULONG *Data; } s_DrawPiece[%d] = {\n' % len(PIECES))
    for k, w in PIECES:
        o.write('    {0x%X, %d, s_Draw_%s},\n' % (OFF[k], len(w), k))
    o.write('};\n')
with open(sys.argv[2], 'a') as o:
    def tab(n, a, cm):
        o.write('static const ULONG %s[%d] = {\n' % (n, len(a)) + ''.join('    0x%08X,  /* %s */\n' % z for z in zip(a, cm)) + '};\n')
    o.write('#define BIG_W %d\n#define BIG_H %d\n#define DRAW_AT_DST 0x%X\n#define DRAW_AT_SRC 0x%X\n#define BIG_FILL_WORD 0x%08X\n#define SCREEN_W 768\n#define SCREEN_H 1024\n#define VAR_SCREEN_COPY 2\n#define VAR_SCREEN_QUAD 3\n' % (
        BW, BH, AT_DST, AT_SRC, 0xFF000000 | unorm(0.6) << 16 | unorm(0.4) << 8 | unorm(0.2)))
    for v, (name, o_, n_, pl) in enumerate(big):
        tab('s_BigCmd%d' % v, o_, n_)
        o.write('static const DRAW_PATCH s_BigPatch%d[%d] = {\n' % (v, len(pl)) + ''.join('    {%d, 0x%X, %d, %d},  /* %s */\n' % x for x in pl) + '};\n')
    o.write('static const struct { const ULONG *Cmd; ULONG Len; const DRAW_PATCH *Patch; ULONG NPatch; const CHAR *Name; } s_BigVar[%d] = {\n' % len(big))
    for v, (name, o_, n_, pl) in enumerate(big):
        o.write('    {s_BigCmd%d, %d, s_BigPatch%d, %d, "%s"},\n' % (v, len(o_), v, len(pl), name))
    o.write('};\n')
print([(b[0], len(b[1]), [p[4] for p in b[3]]) for b in built])

# ---- the screen driver's copy (t550disp/blit_gen.h): any target, source, rectangle, part and turn.
# Every number that differs from copy to copy is found by building the same list with other sizes and comparing; the
# formula of each such word is then checked against more builds, so no register field is computed by hand in C.
if len(sys.argv) > 3:
    COUNT = False
    def one(w, h, p, tw, th, tp):
        global W, H, PITCH, TW, TH, TPITCH
        W, H, PITCH, TW, TH, TPITCH = w, h, p, tw, th, tp
        o_, n_, p_, a_, _ = build('VST', 'FST', [I_, O_], 'VBB')
        return list(o_), list(n_), dict(p_), dict(a_)
    base, notes_, pp, aa = one(768, 1024, 3072, 1024, 768, 4096)
    at = lambda name, k=0: [i for i, n in enumerate(notes_) if n == 'PKT0 ' + name][-1] + 1 + k
    words = {                                   # word -> (index, formula)
        'FBDIM': (at('RB_FRAME_BUFFER_DIMENSION'), lambda w, h, p, tw, th, tp: V('RB_FRAME_BUFFER_DIMENSION', WIDTH=w, HEIGHT=h)),
        'BUFINFO': (at('RB_MRT0_BUF_INFO'), lambda w, h, p, tw, th, tp: V('RB_MRT0_BUF_INFO', COLOR_FORMAT='RB_R8G8B8A8_UNORM',
                    COLOR_TILE_MODE='LINEAR', COLOR_BUF_PITCH=p, COLOR_SWAP='WZYX')),
        'SCREENBR': (at('GRAS_SC_SCREEN_SCISSOR_TL', 1), lambda w, h, p, tw, th, tp: V('GRAS_SC_SCREEN_SCISSOR_BR', X=w - 1, Y=h - 1)),
        'RENDER': (at('RB_RENDER_CONTROL'), lambda w, h, p, tw, th, tp: V('RB_RENDER_CONTROL', BIN_WIDTH=(w + 31) // 32 * 32)),
        'WINTL': (at('GRAS_SC_WINDOW_SCISSOR_TL'), lambda *a: 0),
        'WINBR': (at('GRAS_SC_WINDOW_SCISSOR_TL', 1), lambda w, h, p, tw, th, tp: V('GRAS_SC_WINDOW_SCISSOR_BR', X=w - 1, Y=h - 1)),
    }
    tx = [i for i, n in enumerate(notes_) if n == 'PKT3 CP_LOAD_STATE'][3]      # VS, FS, sampler, picture
    words['TEX1'] = (tx + 4, lambda w, h, p, tw, th, tp: tex('A3XX_TEX_CONST', 1, WIDTH=tw, HEIGHT=th, PITCHALIGN=3))
    words['TEX2'] = (tx + 5, lambda w, h, p, tw, th, tp: tex('A3XX_TEX_CONST', 2, INDX=0, PITCH=tp))
    vp = at('GRAS_CL_VPORT_XOFFSET')
    for q in [(768, 1024, 3072, 1024, 768, 4096), (800, 600, 3200, 640, 480, 2560), (64, 32, 256, 37, 5, 256), (1000, 7, 4096, 8191, 8191, 32768)]:
        if q[0] % 32 == 0:                      # build() itself only takes whole tiles
            o_ = one(*q)[0]
            for n, (i, fm) in words.items():
                assert o_[i] == fm(*q), (n, i, hex(o_[i]), hex(fm(*q)))
            var = {i for i, _ in words.values()} | {vp + k for k in range(4)}
            assert all(a == b or i in var for i, (a, b) in enumerate(zip(o_, base))) and len(o_) == len(base)
    # each formula is linear in its fields: C gets the constant and the two factors, checked over many values
    lin = {}
    def fit(n, fa, xs, ys):
        c = fa(0, 0); a = fa(1, 0) - c; b = fa(0, 1) - c
        assert all(fa(x, y) == c + x * a + y * b for x in xs for y in ys), n
        lin[n] = (c, a, b)
    R_ = [0, 1, 31, 32, 767, 768, 1023, 4095]
    fit('FBDIM', lambda x, y: V('RB_FRAME_BUFFER_DIMENSION', WIDTH=x, HEIGHT=y), R_, R_)
    fit('BUFINFO', lambda x, y: V('RB_MRT0_BUF_INFO', COLOR_FORMAT='RB_R8G8B8A8_UNORM', COLOR_TILE_MODE='LINEAR', COLOR_BUF_PITCH=x * 32, COLOR_SWAP='WZYX'), [0, 1, 4, 96, 100, 511, 1023], [0, 1])
    fit('SCREENBR', lambda x, y: V('GRAS_SC_SCREEN_SCISSOR_BR', X=x, Y=y), R_, R_)
    fit('RENDER', lambda x, y: V('RB_RENDER_CONTROL', BIN_WIDTH=x * 32), [0, 1, 24, 25, 128], [0, 1])
    fit('WINTL', lambda x, y: V('GRAS_SC_WINDOW_SCISSOR_TL', X=x, Y=y), R_, R_)
    fit('WINBR', lambda x, y: V('GRAS_SC_WINDOW_SCISSOR_BR', X=x, Y=y), R_, R_)
    fit('TEX1', lambda x, y: tex('A3XX_TEX_CONST', 1, WIDTH=x, HEIGHT=y, PITCHALIGN=3), R_, R_)
    fit('TEX2', lambda x, y: tex('A3XX_TEX_CONST', 2, INDX=0, PITCH=x), [0, 128, 3072, 32768], [0, 1])
    # corners are given in pixels / 8192 (exact), so the view port is the same for every target
    vport = [f(-0.5), f(8192.0), f(-0.5), f(8192.0)]
    INT = {e.get('name'): int(e.get('pos')) for b in _A3.iter(rnn.NS + 'bitset') if b.get('name') == 'A3XX_INT0' for e in b.iter(rnn.NS + 'bitfield')}
    MASK = 0
    for n in ['RBBM_AHB_ERROR', 'RBBM_ATB_BUS_OVERFLOW', 'CP_T0_PACKET_IN_IB', 'CP_OPCODE_ERROR', 'CP_RESERVED_BIT_ERROR', 'CP_HW_FAULT', 'CP_IB1_INT',
              'CP_IB2_INT', 'CP_RB_INT', 'CP_REG_PROTECT_FAULT', 'CP_AHB_ERROR_HALT', 'CACHE_FLUSH_TS', 'UCHE_OOB_ACCESS']:       # a3xx_gpu.c A3XX_INT0_MASK
        MASK |= 1 << INT[n]
    with open(sys.argv[3], 'w') as o:
        o.write('/* generated by tools/gpu/gen.py from freedreno\'s a3xx.xml / adreno_pm4.xml (Mesa, MIT licence); do not edit by hand */\n')
        for k in ('CLEAR_CMD', '0_MASK', '0_STATUS'):
            o.write('#define REG_INT_%s 0x%03X\n' % (k, r.reg('RBBM_INT_' + k)))
        o.write('#define INT_MASK 0x%08X\n#define INT_FENCE 0x%08X\n' % (MASK, 1 << INT['CACHE_FLUSH_TS']))
        for n, (c, a, b) in lin.items():
            o.write('#define BLIT_I_%s %d\n#define BLIT_%s(x, y) (0x%XU + (ULONG)(x) * 0x%XU + (ULONG)(y) * 0x%XU)\n' % (n, words[n][0], n, c, a, b))
        for i in range(4):
            base[vp + i] = vport[i]
        o.write('#define BLIT_WORDS %d\nstatic const ULONG s_Blit[BLIT_WORDS] = {\n' % len(base) + ''.join('    0x%08X,  /* %s */\n' % z for z in zip(base, notes_)) + '};\n')
        o.write('/* addresses: word = (address >> shift) | or; where: 0 target, 1 source, 2 vertex shader, 3 pixel shader, 4 corners */\n')
        o.write('static const struct { USHORT Index; UCHAR Where, Shr, Or; } s_BlitAddr[%d] = {\n' % len(pp))
        for k, i in pp.items():
            shr = addr_shr(aa[k])
            assert shr == -MESA_SHIFT[k], k
            o.write('    {%d, %d, %d, %d},  /* %s */\n' % (i, {'TARGET': 0, 'TEX': 1, 'VST': 2, 'FST': 3, 'VBB': 4}[k.replace('_LOAD', '')], shr, st if k.endswith('_LOAD') else 0, k))
        o.write('};\n')
        for nm, w_ in (('Vs', VSDEF['VST'][0]), ('Fs', FSDEF['FST'][0])):
            o.write('static const ULONG s_Blit%s[%d] = {%s};\n' % (nm, len(w_), ', '.join('0x%08X' % x for x in w_)))
