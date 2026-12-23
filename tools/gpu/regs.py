# registers, fields and numbers of the Adreno a3xx as C macros (common/a3xx.h), from freedreno's XML
# usage: regs.py XMLDIR OUT.h
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rnn
import xml.etree.ElementTree as ET
R = sys.argv[1]
r = rnn.Rnn([R + '/adreno_common.xml', R + '/adreno_pm4.xml', R + '/a3xx.xml'])
REGS = '''PC_VERTEX_REUSE_BLOCK_CNTL GRAS_SC_CONTROL RB_MSAA_CONTROL GRAS_CL_GB_CLIP_ADJ GRAS_TSE_DEBUG_ECO TPL1_TP_VS_TEX_OFFSET
TPL1_TP_FS_TEX_OFFSET TPL1_TP_FS_BORDER_COLOR_BASE_ADDR VPC_VARY_CYLWRAP_ENABLE_0 UNKNOWN_0E43 UNKNOWN_0F03 SP_MODE_CONTROL UNKNOWN_0C3D HLSQ_PERFCOUNTER0_SELECT
HLSQ_CONST_VSPRESV_RANGE_REG UCHE_CACHE_INVALIDATE0_REG UCHE_CACHE_INVALIDATE1_REG GRAS_CL_CLIP_CNTL GRAS_SU_POINT_MINMAX GRAS_SU_POINT_SIZE PC_RESTART_INDEX
RB_WINDOW_OFFSET RB_BLEND_RED GRAS_CL_USER_PLANE0_X PC_VSTREAM_CONTROL RB_FRAME_BUFFER_DIMENSION RB_MRT0_CONTROL RB_MRT0_BUF_INFO RB_MRT0_BUF_BASE
RB_MRT0_BLEND_CONTROL SP_FS_IMAGE_OUTPUT0_REG GRAS_SC_SCREEN_SCISSOR_TL GRAS_SC_SCREEN_SCISSOR_BR RB_MODE_CONTROL RB_RENDER_CONTROL RB_ALPHA_REF
RB_STENCIL_CONTROL RB_STENCILREFMASK RB_DEPTH_CONTROL GRAS_SU_MODE_CONTROL GRAS_SU_POLY_OFFSET_SCALE GRAS_SU_POLY_OFFSET_OFFSET PC_PRIM_VTX_CNTL GRAS_SC_WINDOW_SCISSOR_TL
GRAS_SC_WINDOW_SCISSOR_BR GRAS_CL_VPORT_XOFFSET RB_Z_CLAMP_MIN HLSQ_CONTROL_0_REG HLSQ_CONTROL_1_REG HLSQ_CONTROL_2_REG HLSQ_CONTROL_3_REG
HLSQ_VS_CONTROL_REG HLSQ_FS_CONTROL_REG SP_SP_CTRL_REG SP_VS_LENGTH_REG SP_VS_CTRL_REG0 SP_VS_CTRL_REG1 SP_VS_PARAM_REG SP_VS_OUT0_REG SP_VS_VPC_DST0_REG
SP_VS_OBJ_OFFSET_REG SP_VS_PVT_MEM_PARAM_REG SP_FS_LENGTH_REG SP_FS_CTRL_REG0 SP_FS_CTRL_REG1 SP_FS_OBJ_OFFSET_REG SP_FS_PVT_MEM_PARAM_REG SP_FS_OUTPUT_REG
SP_FS_MRT0_REG VPC_ATTR VPC_PACK VPC_VARYING_INTERP0_MODE VPC_VARYING_PS_REPL0_MODE SP_FS_FLAT_SHAD_MODE_REG_0 VFD_PERFCOUNTER0_SELECT VFD_FETCH0_INSTR_0
VFD_DECODE0_INSTR VFD_CONTROL_0 VFD_CONTROL_1 VFD_VS_THREADING_THRESHOLD VFD_INDEX_MIN
RB_DEPTH_INFO RB_DEPTH_PITCH RB_STENCIL_INFO RB_STENCIL_PITCH RB_STENCILREFMASK_BF RB_COPY_CONTROL RB_COPY_DEST_BASE RB_COPY_DEST_PITCH RB_COPY_DEST_INFO VSC_BIN_SIZE'''.split()
ENUMS = ['a3xx_render_mode', 'a3xx_msaa_samples', 'a3xx_cache_opcode', 'a3xx_tile_mode', 'a3xx_color_fmt', 'a3xx_color_swap', 'a3xx_vtx_fmt', 'a3xx_tex_fmt', 'a3xx_tex_filter',
         'a3xx_tex_clamp', 'a3xx_tex_swiz', 'a3xx_tex_type', 'a3xx_rb_blend_opcode', 'adreno_rb_blend_factor', 'a3xx_rop_code', 'adreno_compare_func', 'a3xx_threadsize',
         'a3xx_threadmode', 'a3xx_instrbuffermode', 'a3xx_intp_mode', 'adreno_pa_su_sc_draw', 'pc_di_primtype', 'pc_di_index_size', 'pc_di_src_sel', 'pc_di_vis_cull_mode',
         'adreno_state_block', 'adreno_state_type', 'adreno_state_src', 'adreno_rb_depth_format', 'adreno_stencil_op', 'adreno_rb_copy_control_mode']
PM4 = ['CP_NOP', 'CP_WAIT_FOR_IDLE', 'CP_INVALIDATE_STATE', 'CP_LOAD_STATE', 'CP_EVENT_WRITE', 'CP_DRAW_INDX', 'CP_SET_BIN', 'CP_INDIRECT_BUFFER_PFE']
EVENTS = ['CACHE_FLUSH', 'HLSQ_FLUSH', 'CACHE_FLUSH_TS']
seen, out = {}, []
def d(name, text, args=''):
    if name in seen:
        assert seen[name] == text, (name, text, seen[name])
        return
    seen[name] = text
    out.append('#define %s%s %s' % (name, args, text))
def bits(prefix, fields):
    for k, f in fields.items():
        lo, hi = (int(f.get('pos')),) * 2 if f.get('pos') is not None else (int(f.get('low')), int(f.get('high')))
        shr = int(f.get('shr', '0'))
        m = (1 << (hi - lo + 1)) - 1
        if f.get('type') == 'boolean':
            d('%s_%s' % (prefix, k), '0x%08Xu' % (1 << lo))
        else:
            d('%s_%s' % (prefix, k), '((((A3_U32)(x)%s) & 0x%Xu) << %d)' % (' >> %d' % shr if shr else '', m, lo), '(x)')
            d('%s_%s_MASK' % (prefix, k), '0x%08Xu' % (m << lo))
for n in REGS:
    if n not in r.regs and n.endswith('_REG') and n[:-4] in r.regs:
        n = n[:-4]
    if n not in r.regs:
        sys.exit('no register ' + n)
    d('REG_' + n, '0x%04Xu' % r.reg(n))
    bits('A3_' + n, r.fields(r.regs[n][1]))
A3 = ET.parse(R + '/a3xx.xml').getroot()
for dom in ('A3XX_TEX_SAMP', 'A3XX_TEX_CONST'):
    for x in [q for q in A3.iter(rnn.NS + 'domain') if q.get('name') == dom][0].iter(rnn.NS + 'reg32'):
        bits(dom.replace('A3XX', 'A3') + x.get('name'), {b.get('name'): b for b in x.iter(rnn.NS + 'bitfield')})
def every(e):
    """values without a number count on, as in C"""
    v, n = {}, -1
    for f in ('adreno_common.xml', 'adreno_pm4.xml', 'a3xx.xml'):
        for q in ET.parse(R + '/' + f).getroot().iter(rnn.NS + 'enum'):
            if q.get('name') == e:
                for w in q.findall(rnn.NS + 'value'):
                    n = int(w.get('value'), 0) if w.get('value') else n + 1
                    v[w.get('name')] = n
    if not v:
        sys.exit('no enum ' + e)
    return v
for e in ENUMS:
    for k, v in every(e).items():
        if not k.startswith('DI_PT_PATCHES'):
            d(k if k.startswith(('A3XX', 'DI_', 'RB_', 'VFMT', 'TFMT', 'FACTOR', 'BLEND', 'ROP', 'FUNC', 'INDEX_')) else 'A3_' + k, '0x%Xu' % v)
for k in PM4:
    d(k, '0x%Xu' % r.enums['adreno_pm4_type3_packets'][k])
for k in EVENTS:
    d('EV_' + k, '%du' % r.enums['vgt_event_type'][k])
with open(sys.argv[2], 'w') as o:
    o.write('/* generated by tools/gpu/regs.py from freedreno\'s a3xx.xml, adreno_common.xml and adreno_pm4.xml (Mesa, MIT licence);\n   do not edit by hand */\n'
            '#ifndef T550_A3XX_H\n#define T550_A3XX_H\ntypedef unsigned int A3_U32;\n' + '\n'.join(out) + '\n#endif\n')
print(len(out), 'macros')
