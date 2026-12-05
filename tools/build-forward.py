#!/usr/bin/env python3
# build-forward.py: Z12RAYS's ray-traced shadows for BeamNG's forward-lit surfaces (see shaders/kernels/z12rays_rt_forward.hlsli).
#
# For every forward shader of the game that samples the sun's shadow maps (translucent and planar-reflection materials:
# defaultMat / defaultMatV0 / terrainMat with MFT_ForwardShading + MFT_IsTranslucentRecvShadows; water; particles, vertex
# and fragment stage) as the game compiled it (its shader cache: file + stage + defines -> SPIR-V), this compiles the
# game's own source with the same defines and register shifts plus Z12RAYS_RT_FORWARD, from a copy of the game's shader tree
# patched at each shadow-map lookup, then:
#   - gives every resource the game's binding (by name, from the game's SPIR-V: the engine places the cube texture array
#     itself), checks that Z12RAYS's own resources are only in sets 5 and 6 and the game's never are, that the stage interface
#     (locations, types, built-ins) is the game's, and validates the module;
#   - installs <game hash>.spv and index.txt into ~/.local/lib/z12rays/fwd/ (the RT core reads the index at game start and
#     builds a replacement pipeline next to each game pipeline that uses one of these shaders).
# Re-run after the game updates or compiles new materials (new vehicles/maps); unchanged shaders come from the cache.
# The game must have run once (its shader cache lists what it compiled). Normally run by tools/build-kernels.py.
# Usage: build-forward.py [-j N] [--only HASH] [--keep]   (environment: BNG_DIR, BNG_USER, DXC, Z12RAYS_LIB)
import argparse, concurrent.futures, hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile

HERE = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'shaders', 'kernels')   # (z12rays_rt_forward.hlsli)
WINDOWS = os.name == 'nt'
LOCAL = os.environ.get('LOCALAPPDATA') or os.path.join(os.path.expanduser('~'), 'AppData', 'Local')   # (Windows)
G = os.environ.get('BNG_DIR', os.path.expanduser('~/.local/share/Steam/steamapps/common/BeamNG.drive'))
USER = os.environ.get('BNG_USER', os.path.join(LOCAL, 'BeamNG', 'BeamNG.drive', 'current') if WINDOWS
                      else os.path.expanduser('~/.local/share/BeamNG/BeamNG.drive/current'))
DXC = os.environ.get('DXC') or shutil.which('dxc') or 'dxc'   # (the DirectX shader compiler; on Windows the installer's z12rays-dxc.exe)
WORK = os.path.join(os.path.join(LOCAL, 'z12rays', 'cache') if WINDOWS else (os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache')), 'z12rays-fwd')
DEST = os.path.join(os.environ.get('Z12RAYS_LIB', os.path.join(LOCAL, 'z12rays') if WINDOWS else os.path.expanduser('~/.local/lib/z12rays')), 'fwd')
PATCH_VERSION = 6   # (bump when the patches below change: cached outputs are rebuilt)

# ---------------------------------------------------------------- shader cache (msgpack: version, then [key, key, spirv words] entries)
def mp_unpack(b, i):
    t = b[i]
    if t <= 0x7f: return t, i + 1
    if t >= 0xe0: return t - 256, i + 1
    if 0x80 <= t <= 0x8f or t in (0xde, 0xdf):
        if t <= 0x8f: n, i = t & 15, i + 1
        else: sz = 2 if t == 0xde else 4; n = int.from_bytes(b[i+1:i+1+sz], 'big'); i += 1 + sz
        d = {}
        for _ in range(n):
            k, i = mp_unpack(b, i); v, i = mp_unpack(b, i); d[k] = v
        return d, i
    if 0x90 <= t <= 0x9f or t in (0xdc, 0xdd):
        if t <= 0x9f: n, i = t & 15, i + 1
        else: sz = 2 if t == 0xdc else 4; n = int.from_bytes(b[i+1:i+1+sz], 'big'); i += 1 + sz
        a = []
        for _ in range(n):
            v, i = mp_unpack(b, i); a.append(v)
        return a, i
    if 0xa0 <= t <= 0xbf: n = t & 31; return b[i+1:i+1+n].decode('utf-8', 'replace'), i + 1 + n
    if t in (0xd9, 0xda, 0xdb):
        sz = {0xd9: 1, 0xda: 2, 0xdb: 4}[t]; n = int.from_bytes(b[i+1:i+1+sz], 'big'); i += 1 + sz
        return b[i:i+n].decode('utf-8', 'replace'), i + n
    if t in (0xc4, 0xc5, 0xc6):
        sz = {0xc4: 1, 0xc5: 2, 0xc6: 4}[t]; n = int.from_bytes(b[i+1:i+1+sz], 'big'); i += 1 + sz
        return bytes(b[i:i+n]), i + n
    if t == 0xc0: return None, i + 1
    if t in (0xc2, 0xc3): return t == 0xc3, i + 1
    if t in (0xcc, 0xcd, 0xce, 0xcf):
        sz = {0xcc: 1, 0xcd: 2, 0xce: 4, 0xcf: 8}[t]; return int.from_bytes(b[i+1:i+1+sz], 'big'), i + 1 + sz
    if t in (0xd0, 0xd1, 0xd2, 0xd3):
        sz = {0xd0: 1, 0xd1: 2, 0xd2: 4, 0xd3: 8}[t]; return int.from_bytes(b[i+1:i+1+sz], 'big', signed=True), i + 1 + sz
    if t == 0xca: return struct.unpack('>f', b[i+1:i+5])[0], i + 5
    if t == 0xcb: return struct.unpack('>d', b[i+1:i+9])[0], i + 9
    raise ValueError('msgpack type 0x%x at %d' % (t, i))

def fnv64(b):   # the RT core's hash of a shader module (FNV-1a over the SPIR-V bytes)
    h = 1469598103934665603
    for c in b:
        h = ((h ^ c) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h

def parse_key(k):   # "file Stage NAME : VALUE NAME : VALUE ..." (values may be empty)
    toks = k.split(' ')
    f, st = toks[0], toks[1]
    rest = ' '.join(toks[2:])
    parts = rest.split(' : ')
    defs, cur = {}, parts[0]
    for p in parts[1:]:
        sp = p.split(' ')
        val, nxt = (sp[0], None) if len(sp) == 1 else (' '.join(sp[:-1]), sp[-1])
        defs[cur] = val
        cur = nxt
    return f, st, defs

def read_cache(path):
    b = open(path, 'rb').read()
    i = 0
    _, i = mp_unpack(b, i)   # version
    out = []
    while i < len(b):
        try:
            e, i = mp_unpack(b, i)
            words = e[2]
            spv = struct.pack('<%dI' % len(words), *words)
            f, st, defs = parse_key(e[0])
        except (IndexError, KeyError, TypeError, ValueError, struct.error):   # (cut short: the game may be writing it)
            print('note: the game\'s shader cache ends early after %d entries (the game may be writing it); using those' % len(out), file=sys.stderr)
            break
        out.append({'file': f, 'stage': st, 'defs': defs, 'spv': spv, 'hash': '%016x' % fnv64(spv)})
    return out

# ---------------------------------------------------------------- SPIR-V helpers
def words(spv): return list(struct.unpack('<%dI' % (len(spv) // 4), spv))
def insts(w):
    i = 5
    while i < len(w):
        op, ln = w[i] & 0xFFFF, w[i] >> 16
        if ln == 0: raise ValueError('bad SPIR-V')
        yield i, op, ln
        i += ln
def lit_str(w, a, b): return struct.pack('<%dI' % (b - a), *w[a:b]).split(b'\0')[0].decode('utf-8', 'replace')

def resources(w):
    """name -> (set, binding) of every decorated resource; and the decoration word positions per id"""
    names, sets, binds = {}, {}, {}
    for i, op, ln in insts(w):
        if op == 5: names[w[i + 1]] = lit_str(w, i + 2, i + ln)                  # OpName
        elif op == 71 and ln >= 4:                                               # OpDecorate
            if w[i + 2] == 34: sets[w[i + 1]] = (i + 3, w[i + 3])
            elif w[i + 2] == 33: binds[w[i + 1]] = (i + 3, w[i + 3])
    res = {}
    for id_, (pos, s) in sets.items():
        res[names.get(id_, '#%d' % id_)] = (s, binds[id_][1] if id_ in binds else None, id_)
    return res, sets, binds, names

BUILTINS = {0: 'Position', 1: 'PointSize', 3: 'ClipDistance', 4: 'CullDistance', 5: 'VertexId', 6: 'InstanceId', 7: 'PrimitiveId',
            9: 'Layer', 10: 'ViewportIndex', 15: 'FragCoord', 17: 'FrontFacing', 18: 'SampleId', 19: 'SamplePosition',
            20: 'SampleMask', 22: 'FragDepth', 42: 'VertexIndex', 43: 'InstanceIndex'}
QUALIFIERS = {13: 'NoPerspective', 14: 'Flat', 16: 'Centroid', 17: 'Sample'}

def interface(w):
    """the stage interface: (storage class, location or built-in [+ interpolation], type) per decorated Input/Output
    variable, the type spelled out structurally so two modules compare (read straight from the SPIR-V words)"""
    deco, types, consts, ptrs = {}, {}, {}, []
    for i, op, ln in insts(w):
        if op == 71 and ln >= 3:                                                 # OpDecorate
            tid, d = w[i + 1], w[i + 2]
            if d == 30 and ln >= 4: deco[tid] = 'Location %d' % w[i + 3] + deco.get(tid, '')
            elif d == 11 and ln >= 4: deco[tid] = 'BuiltIn %s' % BUILTINS.get(w[i + 3], str(w[i + 3])) + deco.get(tid, '')
            elif d in QUALIFIERS: deco[tid] = deco.get(tid, '') + ' ' + QUALIFIERS[d]
        elif 19 <= op <= 39: types[w[i + 1]] = (op, w[i + 2:i + ln])            # OpType*
        elif op == 43 and ln >= 4: consts[w[i + 2]] = w[i + 3]                  # OpConstant
        elif op == 59 and ln >= 4 and w[i + 3] in (1, 3): ptrs.append((w[i + 2], w[i + 1], w[i + 3]))   # OpVariable Input/Output
    def spell(t, depth=0):
        op, a = types.get(t, (0, []))
        if depth > 8 or op == 0: return '?'
        if op == 20: return 'bool'
        if op == 21: return ('i' if a[1] else 'u') + str(a[0])
        if op == 22: return 'f' + str(a[0])
        if op in (23, 24): return '%s%s%d' % ('v' if op == 23 else 'm', spell(a[0], depth + 1), a[1])
        if op == 28: return '%s[%s]' % (spell(a[0], depth + 1), consts.get(a[1], '?'))
        if op == 29: return spell(a[0], depth + 1) + '[]'
        if op == 30: return '{' + ','.join(spell(m, depth + 1) for m in a) + '}'
        if op == 32: return '*' + spell(a[1], depth + 1)
        return 'op%d' % op
    return {('Input' if sc == 1 else 'Output', deco[v], spell(t)) for v, t, sc in ptrs if v in deco}

SPIRV_VAL = shutil.which('spirv-val')   # (optional: SPIRV-Tools' validator; dxc validates what it emits either way)

# ---------------------------------------------------------------- the patched source tree
def must_sub(text, old, new, path, count=1):
    n = text.count(old)
    if n != count: raise SystemExit('patch anchor found %d times (want %d) in %s:\n%s' % (n, count, path, old))
    return text.replace(old, new)

def patch_tree(src):
    def edit(rel, fn):
        p = os.path.join(src, rel)
        t = open(p, encoding='utf-8').read()   # (UTF-8 throughout: not Windows' code page)
        t2 = fn(t, p)
        open(p, 'w', encoding='utf-8').write(t2)
    inc = '#ifdef Z12RAYS_RT_FORWARD\n#include "z12rays_rt_forward.hlsli"\n#endif\n'
    # the sun's shadow-map lookup of a forward material (the game's cascades, then its vehicle map) runs only where Z12RAYS's ray is
    # not used: the game's block is moved into the else branch as it is (matched, not written out here)
    pssm_re = re.compile(r'    float pssmShadow = (calcShadowPSSM\([^\n]*\n#if BNG_HLSL_MODEL >= 6\n(?:[^\n]*\n)*?#endif\n)')
    pssm_new = ('    float pssmShadow = 1.0;\n'
                '#ifdef Z12RAYS_RT_FORWARD\n'
                '    [branch] if (z12raysFwdActive()) pssmShadow = z12raysFwdSurfaceVis(wsPosition, material.geomNormalWS, material.vpos.xy);\n'
                '    else\n'
                '#endif\n'
                '    {\n'
                '    pssmShadow = \\1'
                '    }\n')
    def must_resub(t, rx, new, path):
        t2, n = rx.subn(new, t)
        if n != 1: raise SystemExit('patch pattern found %d times (want 1) in %s: %s' % (n, path, rx.pattern))
        return t2
    def perm(fname):
        def f(t, p):
            t = must_sub(t, 'float3 %s(Material material, uint4 inLightId, float3 wsPosition) {' % fname,
                         inc + 'float3 %s(Material material, uint4 inLightId, float3 wsPosition) {' % fname, p)
            return must_resub(t, pssm_re, pssm_new, p)
        return f
    def cluster(t, p):
        # the forward lights cast no shadows in the game: rays for the strongest light and a weighted pick from the rest (Z12RAYS_FWD_LOCAL rays)
        t = must_sub(t, '#include "shaders/common/lighting/clustered/cluster_common.h.hlsl"\n',
                     '#include "shaders/common/lighting/clustered/cluster_common.h.hlsl"\n' + inc, p)
        t = must_sub(t, '    for (uint i = 0; i < cell.count; ++i)\n',
                     '#ifdef Z12RAYS_RT_FORWARD\n'
                     '    // shadow rays: the strongest light here, and one pick from the rest in proportion to its light whose\n'
                     '    // visibility scales the rest (the first lights in cluster order, the rest unshadowed, shadowed a different\n'
                     '    // set of lamps in each cluster: blocks along the cluster grid). Lights are added unshadowed below; the\n'
                     '    // hidden parts come off after the loop\n'
                     '    const uint z12raysMaxRays = z12raysFwdActive() ? z12raysFrame.Load(Z12RAYS_FWD_LOCAL) : 0u;\n'
                     '    const float2 z12raysPix = frac(wsPosition.xy * 7.13 + wsPosition.zz * 3.71) * 4096.0;\n'
                     '    float3 z12raysC0D = 0, z12raysC0S = 0, z12raysRD = 0, z12raysRS = 0;\n'
                     '    float z12raysW0 = 0, z12raysRestW = 0;\n'
                     '    uint z12raysI0 = 0xFFFFFFFFu, z12raysPk = 0xFFFFFFFFu;\n'
                     '    uint z12raysRng = (uint(z12raysPix.x) * 1973u + uint(z12raysPix.y) * 9277u + z12raysFrame.Load(Z12RAYS_FRAME_NO) * 26699u) | 1u;\n'
                     '#endif\n'
                     '    for (uint i = 0; i < cell.count; ++i)\n', p)
        t = must_sub(t, '        outSpecular += (D * F * G) * irradiance * lightColorOut;\n    }\n',
                     '        outSpecular += (D * F * G) * irradiance * lightColorOut;\n'
                     '#ifdef Z12RAYS_RT_FORWARD\n'
                     '        const float z12raysW = irradiance * max(lightColorOut.r, max(lightColorOut.g, lightColorOut.b));\n'
                     '        if (z12raysMaxRays > 0u && z12raysW > 0.003) {   // (a ray candidate: adds a visible amount here)\n'
                     '            float3 z12raysXD = lightColorOut * irradiance, z12raysXS = (D * F * G) * irradiance * lightColorOut;\n'
                     '            float z12raysXW = z12raysW; uint z12raysXI = lightIdx;\n'
                     '            if (z12raysW > z12raysW0) {   // (the new strongest; the one it displaces joins the rest)\n'
                     '                z12raysXD = z12raysC0D; z12raysXS = z12raysC0S; z12raysXW = z12raysW0; z12raysXI = z12raysI0;\n'
                     '                z12raysC0D = lightColorOut * irradiance; z12raysC0S = (D * F * G) * irradiance * lightColorOut; z12raysW0 = z12raysW; z12raysI0 = lightIdx;\n'
                     '            }\n'
                     '            if (z12raysXI != 0xFFFFFFFFu) {\n'
                     '                z12raysRD += z12raysXD; z12raysRS += z12raysXS; z12raysRestW += z12raysXW;\n'
                     '                if (float(pcgNext(z12raysRng) >> 8) * (1.0 / 16777216.0) * z12raysRestW < z12raysXW) z12raysPk = z12raysXI;\n'
                     '            }\n'
                     '        }\n'
                     '#endif\n'
                     '    }\n'
                     '#ifdef Z12RAYS_RT_FORWARD\n'
                     '    if (z12raysI0 != 0xFFFFFFFFu) {\n'
                     '        const ClusterLight z12raysL0 = clusterLightsFwd[z12raysI0];\n'
                     '        const float z12raysV0 = z12raysFwdLocalVis(wsPosition, wsNormal, z12raysL0.positionWS, z12raysL0.sourceRadius, z12raysPix, 0u, z12raysL0.shadowViewCount > 0.5 && z12raysL0.ownerId == 0);\n'
                     '        outDiffuse -= z12raysC0D * (1.0 - z12raysV0); outSpecular -= z12raysC0S * (1.0 - z12raysV0);\n'
                     '    }\n'
                     '    if (z12raysMaxRays > 1u && z12raysPk != 0xFFFFFFFFu) {\n'
                     '        const ClusterLight z12raysLp = clusterLightsFwd[z12raysPk];\n'
                     '        const float z12raysVp = z12raysFwdLocalVis(wsPosition, wsNormal, z12raysLp.positionWS, z12raysLp.sourceRadius, z12raysPix, 1u, z12raysLp.shadowViewCount > 0.5 && z12raysLp.ownerId == 0);\n'
                     '        outDiffuse -= z12raysRD * (1.0 - z12raysVp); outSpecular -= z12raysRS * (1.0 - z12raysVp);\n'
                     '    }\n'
                     '    outDiffuse = max(outDiffuse, 0); outSpecular = max(outSpecular, 0);\n'
                     '#endif\n', p)
        return t
    edit('shaders/common/lighting/clustered/cluster_forward.h.hlsl', cluster)
    def mirror(t, p):   # a car mirror (a material with a focused cubemap): its reflection ray traced (z12raysFwdMirror)
        old = ('    const float3 baseIbl = refMap.SampleLevel(defaultSamplerCube, correctedReflect, calculateEnvMipmap(refMap, material.roughness)).rgb * baseResponse * reflectionNorm;\n')
        new = ('    float3 baseIbl = refMap.SampleLevel(defaultSamplerCube, correctedReflect, calculateEnvMipmap(refMap, material.roughness)).rgb * baseResponse * reflectionNorm;\n'
               '#if defined(Z12RAYS_RT_FORWARD) && !defined(SHADERGEN_CUSTOM_MATERIAL_CBUFFER)\n'
               '    g_fwdPixSpread = z12raysFwdSpread(normalize(reflectVec));   // (screen derivatives: before the branches)\n'
               '    // a traced reflection carries its own occlusion: no material AO, horizon or screen AO on it (the AO pass ran before\n'
               '    // this forward pass: its value here is the surface behind the glass, a mirror housing\'s noisy cavity, a dark cabin)\n'
               '    const float3 z12raysFwdResponse = reflectionFactor * environmentBRDFAprox(material.specColor, material.roughness, dot(-eyeToVert, material.normalsWS));\n'
               '    // one call site for mirrors and smooth glass (two inlined copies of the trace and its shading doubled the shader:\n'
               '    // the driver took minutes to create the pipelines)\n'
               '    const bool z12raysMirrorMat = z12raysFwdIsMirror(material.roughness, material.specColor) || any(getMaterialData().reflectionVectorsPacked != 0);\n'
               '    const bool z12raysGlassBranch = !z12raysMirrorMat && z12raysFwdIsGlass(material.roughness);\n'
               '    // a mirror material whose reflection fans out within a pixel (a perforated chrome grille, a bumpy mesh): one sharp ray per\n'
               '    // pixel sparkled with the camera jitter (a roof grille at night: 0.08 stops frame to frame, the game paused); the game\'s\n'
               '    // cubemap from a fan of 0.15 rad on, blended in from 0.05 (flat door mirrors and smooth trim stay traced)\n'
               '    const float z12raysMirFan = z12raysMirrorMat ? saturate((g_fwdPixSpread - 0.05) * 10.0) : 0.0;\n'
               '    const bool z12raysMirrorTrace = z12raysMirrorMat && z12raysFwdMirrorsOn() && z12raysMirFan < 0.999;\n'
               '    // glass: one pixel of each 2 x 2 block traces, the others take its ray (quad operations: here, outside the branch)\n'
               '    const FwdQuad z12raysQuad = z12raysFwdGlassQuad(z12raysGlassBranch, material.vpos.xy);\n'
               '    float3 z12raysRefl = 0; bool z12raysReflOk = false;\n'
               '    [branch] if (z12raysMirrorTrace || z12raysFwdGlassTraces(z12raysQuad, z12raysGlassBranch))\n'
               '        z12raysReflOk = z12raysFwdReflection(wsPosition, geomNormWS, reflectVec, material.vpos.xy, z12raysGlassBranch, z12raysRefl);\n'
               '    z12raysFwdGlassTake(z12raysQuad, z12raysGlassBranch, z12raysRefl, z12raysReflOk);\n'
               '    if (z12raysReflOk) { baseIbl = lerp(z12raysRefl * (z12raysGlassBranch && z12raysFwdBranchView() ? (float3)1 : z12raysFwdResponse), baseIbl, z12raysMirFan); g_fwdTraced = z12raysMirFan < 0.5; }\n'
               '    else if (z12raysGlassBranch && z12raysFwdBranchView()) { baseIbl = float3(0, 8, 8); g_fwdTraced = true; }\n'
               '    if (z12raysFwdBranchView() && !z12raysGlassBranch) {   // (debug: mirror magenta, neither yellow (red rises with roughness); glass: its reflection at full strength, cyan if the trace failed)\n'
               '        baseIbl = z12raysMirrorMat ? float3(8, 0, 8) : float3(8, 8 * saturate(1 - material.roughness), 0);\n'
               '        g_fwdTraced = true;\n'
               '    }\n'               '#endif\n')
        t = must_sub(t, old, new, p)
        old = ('    float baseVisibility = ambientVisibility.r;\n'
               '#if defined(MFT_DirectionalSpecularAO)\n'
               '    baseVisibility = bngSpecularVisibility(ambientVisibility, material.normalsWS, -eyeToVert, material.roughness, directionalVisibility);\n'
               '#endif\n')
        new = old + ('#ifdef Z12RAYS_RT_FORWARD\n'
               '    if (g_fwdTraced) baseVisibility = 1.0;\n'
               '#endif\n')
        t = must_sub(t, old, new, p)
        old = '        if (ssr.a > 0) {\n            outputFinalColor = max(0, outputFinalColor + ssr.rgb * response * ambientVisibility.r - ssrIbl * ssrVisibility * ssr.a);\n'
        new = ('#ifdef Z12RAYS_RT_FORWARD\n'
               '        if (g_fwdTraced && !ssrCoat) {} else   // (the traced reflection stays: the screen-space one is of what is behind it)\n'
               '#endif\n') + old
        return must_sub(t, old, new, p)
    def glassNoCube(t, p):   # premultiplied glass without a cubemap (a windscreen's inner face): the game adds no reflection at all;
        # real glass reflects 4 % head-on and more at a slant (Schlick, n = 1.5): the traced scene, weighted so
        old = ('        outputFinalColor.rgb += calculateCubeReflection(material, material.positionWS, material.instanceId, material.geomNormalWS, 1.0);\n'
               '    #endif\n')
        new = old + ('#if defined(Z12RAYS_RT_FORWARD) && !defined(MFT_CubeMap) && defined(MFT_NeedOutput_PosWs)   // (without the world position input: no trace)\n'
               '    if (z12raysFwdBranchView()) outputFinalColor.rgb += float3(0, 8, 0);   // (debug: the no-cubemap glass hook ran)\n'
               '    const float3 z12raysV = normalize(eyePosWorld - material.positionWS);   // (the vertex normal: the mapped one needs the tangent input, which the game\'s shader drops)\n'
               '    g_fwdPixSpread = z12raysFwdSpread(reflect(-z12raysV, normalize(material.geomNormalWS)));\n'
               '    const bool z12raysGlassNc = (material.flags & MaterialFlagIsTranslucent_PreMulAlpha) && z12raysFwdIsGlass(material.roughness);\n'
               '    const FwdQuad z12raysQuadNc = z12raysFwdGlassQuad(z12raysGlassNc, material.vpos.xy);   // (one ray per 2 x 2 pixels: z12raysFwdGlassQuad)\n'
               '    float3 z12raysReflNc = 0; bool z12raysOkNc = false;\n'
               '    [branch] if (z12raysFwdGlassTraces(z12raysQuadNc, z12raysGlassNc))\n'
               '        z12raysOkNc = z12raysFwdGlass(material.positionWS, material.geomNormalWS, reflect(-z12raysV, normalize(material.geomNormalWS)), material.vpos.xy, z12raysReflNc);\n'
               '    z12raysFwdGlassTake(z12raysQuadNc, z12raysGlassNc, z12raysReflNc, z12raysOkNc);\n'
               '    if (z12raysOkNc) outputFinalColor.rgb += z12raysReflNc * (0.04 + 0.96 * pow(1.0 - saturate(abs(dot(normalize(material.geomNormalWS), z12raysV))), 5.0));\n'
               '#endif\n')
        return must_sub(t, old, new, p)
    def perm15(t, p):
        t = '#define Z12RAYS_FWD_HAZE 1\n' + t
        return glassNoCube(mirror(perm('calculateTRLightingForward')(t, p), p), p)
    edit('shaders/common/material/shadergen/permutations.h.hlsl', perm15)
    def mirrorV0(t, p):   # V0 materials (no roughness) sample their cubemap's mip 0, a perfect mirror: on forward glass, the traced reflection
        old = ('    outputFinalColor.rgb += refMap.SampleLevel( defaultSamplerCube, correctFocusCubemapReflectVectorV0(reflectVec), 0).rgb * material.ambientOclussion * horizonVis * reflectionNorm * material.cubemapReflectivity;\n')
        new = ('    float3 z12raysCube = refMap.SampleLevel( defaultSamplerCube, correctFocusCubemapReflectVectorV0(reflectVec), 0).rgb * reflectionNorm;\n'
               '#ifdef Z12RAYS_RT_FORWARD\n'
               '    g_fwdPixSpread = z12raysFwdSpread(normalize(reflectVec));\n'
               '    const bool z12raysGlassV0 = z12raysFwdIsGlass(0.0);\n'
               '    const FwdQuad z12raysQuadV0 = z12raysFwdGlassQuad(z12raysGlassV0, material.vpos.xy);   // (one ray per 2 x 2 pixels: z12raysFwdGlassQuad)\n'
               '    float3 z12raysReflV0 = 0; bool z12raysOkV0 = false;\n'
               '    [branch] if (z12raysFwdGlassTraces(z12raysQuadV0, z12raysGlassV0)) z12raysOkV0 = z12raysFwdGlass(wsPosition, geomNormWS, reflectVec, material.vpos.xy, z12raysReflV0);\n'
               '    z12raysFwdGlassTake(z12raysQuadV0, z12raysGlassV0, z12raysReflV0, z12raysOkV0);\n'
               '    if (z12raysOkV0) z12raysCube = z12raysReflV0;\n'               '    if (z12raysFwdBranchView()) z12raysCube = float3(0, 0, 8);   // (debug: the V0 hook ran)\n'
               '#endif\n'
               '    outputFinalColor.rgb += z12raysCube * material.ambientOclussion * horizonVis * material.cubemapReflectivity;\n')
        t = must_sub(t, 'float3 calculateCubeReflectionV0(Material material,', inc + 'float3 calculateCubeReflectionV0(Material material,', p)
        return must_sub(t, old, new, p)
    def permV0(t, p):
        t = '#define Z12RAYS_FWD_HAZE 1\n' + t
        return mirrorV0(perm('calculateTRLightingForwardV0')(t, p), p)
    edit('shaders/common/material/shadergen/v0/permutationsV0.h.hlsl', permV0)
    def water(t, p):
        t = must_sub(t, 'LightDataPSSM getWaterPSSM() {', inc + 'LightDataPSSM getWaterPSSM() {', p)
        old = '          pssmShadow = saturate(calcShadowPSSM(TEX_SAMPLER(shadowMap), worldPos, shadowNormal, PIXEL_DIST, IN.hpos.xy, shadowDotNL));\n'
        new = ('#ifdef Z12RAYS_RT_FORWARD\n'
               '          [branch] if (z12raysFwdActive()) pssmShadow = z12raysFwdSurfaceVis(worldPos, shadowNormal, IN.hpos.xy);\n'
               '          else\n'
               '#endif\n' + old)
        return must_sub(t, old, new, p)
    edit('shaders/common/water/waterP.hlsl', water)
    def partP(t, p):
        t = must_sub(t, '#include "particles.h.hlsl"\n', '#include "particles.h.hlsl"\n' + inc, p)
        m = re.search(r'\n(\s*)sunShadow =\s*calcParticleSunShadow\(', t)
        if not m or t.count('calcParticleSunShadow(') != 1: raise SystemExit('particle shadow call not found in ' + p)
        # the vertex shader multiplied the sun light by the ray-traced visibility: no shadow-map lookup here
        return t[:m.start()] + '\n#ifdef Z12RAYS_RT_FORWARD\n' + m.group(1) + 'if (z12raysFwdActive()) sunShadow = 1.0; else\n#endif' + t[m.start():]
    edit('shaders/common/particles/particlesP.hlsl', partP)
    def partV(t, p):
        t = must_sub(t, '#include "particles.h.hlsl"\n', '#include "particles.h.hlsl"\n' + inc, p)
        old = '    Out.sunLight = pl.sun;\n'
        new = old + ('#ifdef Z12RAYS_RT_FORWARD\n'
                     "    // the sun's visibility at this corner of the billboard (half way to the particle centre), interpolated across it\n"
                     '    [branch] if (useLighting > 0.0f && sunShadowEnabled > 0.0f && z12raysFwdActive()) Out.sunLight *= z12raysFwdPointVis(lerp(In.center, In.pos.xyz, 0.5));\n'
                     '#endif\n')
        return must_sub(t, old, new, p)
    edit('shaders/common/particles/particlesV.hlsl', partV)

def make_tree():
    src = os.path.join(WORK, 'src')
    stamp = os.path.join(WORK, 'src.stamp')
    # (the patches below are this script: its hash is in the stamp, so editing them rebuilds the tree; with only PATCH_VERSION
    # a forgotten bump left the tree as it was and the outputs were recompiled from the old patched sources)
    me = hashlib.sha1(open(os.path.abspath(__file__), 'rb').read()).hexdigest()[:12]
    gstamp = '%s %d %d %s' % (G, PATCH_VERSION, max(os.path.getmtime(os.path.join(dp, f)) for dp, _, fs in os.walk(os.path.join(G, 'shaders')) for f in fs), me)
    if os.path.exists(stamp) and open(stamp, encoding='utf-8').read() == gstamp and os.path.isdir(src): return src, gstamp
    if os.path.isdir(src): shutil.rmtree(src)
    shutil.copytree(os.path.join(G, 'shaders'), os.path.join(src, 'shaders'))
    for dp, _, fs in os.walk(os.path.join(src, 'shaders')):   # the engine resolves "/shaders/..." from the game folder
        for f in fs:
            p = os.path.join(dp, f)
            try: t = open(p, encoding='utf-8').read()
            except UnicodeDecodeError: continue
            if '#include "/shaders' in t: open(p, 'w', encoding='utf-8').write(t.replace('#include "/shaders', '#include "shaders'))
    patch_tree(src)
    open(stamp, 'w', encoding='utf-8').write(gstamp)
    return src, gstamp

# ---------------------------------------------------------------- targets
def kind_of(e):
    f, st, d = e['file'], e['stage'], e['defs']
    if not f.startswith('shaders/'): return None   # (mods generate shaders into the user folder: their sources are not kept)
    base = f.split('/')[-1]
    if base in ('defaultMat.hlsl', 'defaultMatV0.hlsl', 'terrainMat.hlsl') and st == 'Fragment' \
            and 'MFT_ForwardShading' in d and 'MFT_IsTranslucentRecvShadows' in d: return ('fs', 0)
    if base == 'defaultMat.hlsl' and st == 'Fragment' and 'MFT_CubeMap' in d and ('MFT_SceneCubeMap' not in d or 'MFT_ForwardShading' in d): return ('fs', 0)   # (a cubemap: car mirrors among them)
    if base == 'defaultMat.hlsl' and st == 'Fragment' and 'MFT_ForwardShading' in d and 'MFT_IsTranslucent' in d: return ('fs', 0)   # (glass without a cubemap: the inside of a windscreen)
    if base == 'waterP.hlsl' and st == 'Fragment': return ('fs', 1)
    if base == 'particlesP.hlsl' and st == 'Fragment': return ('fs', 2)
    if base == 'particlesV.hlsl' and st == 'Vertex': return ('vs', 2)
    return None

def compile_one(e, src, key, keep):
    out_dir = os.path.join(WORK, 'out')
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, '%s-%s.spv' % (e['hash'], key))
    if os.path.exists(out): return out, None
    prof = {'Fragment': 'ps_6_5', 'Vertex': 'vs_6_5'}[e['stage']]
    tmp = out + '.tmp'
    cmd = [DXC, '-T', prof, '-E', 'main', '-spirv', '-fspv-target-env=vulkan1.2', '-enable-16bit-types',
           '-fvk-b-shift', '16', 'all', '-fvk-t-shift', '47', 'all', '-fvk-u-shift', '31', 'all', '-fvk-s-shift', '0', 'all', '-O3',
           '-I', src, '-I', HERE, '-D', 'Z12RAYS_RT_FORWARD=1']
    for k, v in e['defs'].items(): cmd += ['-D', '%s=%s' % (k, v)]
    cmd += [os.path.join(src, e['file']), '-Fo', tmp]
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    if r.returncode != 0 or not os.path.exists(tmp):
        return None, 'dxc failed:\n' + (r.stdout + r.stderr)[-4000:]
    # the game's bindings for its resources (by name)
    gw = words(e['spv'])
    gres, _, _, _ = resources(gw)
    w = words(open(tmp, 'rb').read())
    res, sets, binds, names = resources(w)
    for name, (s, b, id_) in res.items():
        if name in gres:
            gs, gb, _ = gres[name]
            w[sets[id_][0]] = gs
            if id_ in binds: w[binds[id_][0]] = gb
    open(tmp, 'wb').write(struct.pack('<%dI' % len(w), *w))
    res2, _, _, _ = resources(w)
    errs = []
    for name, (gs, gb, _) in gres.items():
        if gs in (5, 6): errs.append('game resource %s uses set %d' % (name, gs))
        if name in res2 and (res2[name][0], res2[name][1]) != (gs, gb): errs.append('%s: %s vs game %s' % (name, res2[name][:2], (gs, gb)))
    for name, (s, b, _) in res2.items():
        if name not in gres and s not in (5, 6): errs.append('Z12RAYS resource %s in set %d' % (name, s))
    gi, oi = interface(gw), interface(w)
    if e['stage'] == 'Fragment':   # (a fragment shader may read the pixel position the game's left unused: no interface to the vertex stage)
        oi = {x for x in oi if not (x[0] == 'Input' and x[1].startswith('BuiltIn FragCoord'))}
        gi = {x for x in gi if not (x[0] == 'Input' and x[1].startswith('BuiltIn FragCoord'))}
    if gi != oi: errs.append('stage interface differs: game only %s, Z12RAYS only %s' % (sorted(gi - oi), sorted(oi - gi)))
    if SPIRV_VAL:   # (the bindings changed above: validated again when the validator is installed)
        v = subprocess.run([SPIRV_VAL, '--target-env', 'vulkan1.2', tmp], capture_output=True, text=True, errors='replace')
        if v.returncode != 0: errs.append('spirv-val: ' + (v.stdout + v.stderr)[-1500:])
    if errs:
        if not keep: os.remove(tmp)
        return None, '; '.join(errs)
    os.replace(tmp, out)
    return out, None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-j', type=int, default=os.cpu_count() or 8)
    ap.add_argument('--only', default=None)
    ap.add_argument('--keep', action='store_true', help='keep failed outputs (.tmp) for inspection')
    a = ap.parse_args()
    cache = os.path.join(USER, 'temp/shaders/shaders.vk.db')
    if not os.path.isfile(cache):
        print('forward shaders: not built yet, the game has not compiled its materials (%s is missing)' % cache, file=sys.stderr)
        return 2
    src, gstamp = make_tree()
    hdr = b''.join(open(f, 'rb').read() for f in (os.path.join(HERE, 'z12rays_rt_forward.hlsli'), os.path.join(HERE, 'z12rays_rt_common.hlsli'), os.path.abspath(__file__)))   # (this script: its patches are in the outputs too)
    db = read_cache(cache)
    targets, seen = [], set()
    for e in db:
        k = kind_of(e)
        if not k or e['hash'] in seen: continue
        if a.only and e['hash'] != a.only: continue
        seen.add(e['hash'])
        e['kind'] = k
        targets.append(e)
    print('%d shaders in the game cache, %d use the sun shadow maps in forward passes (compiling those)' % (len(db), len(targets)), flush=True)
    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        futs = {}
        for e in targets:
            key = hashlib.sha1(hdr + gstamp.encode() + json.dumps(e['defs'], sort_keys=True).encode() + e['spv']).hexdigest()[:12]
            futs[ex.submit(compile_one, e, src, key, a.keep)] = e
        done, n, step = [], 0, max(1, len(futs) // 10)
        for f in concurrent.futures.as_completed(futs):
            e = futs[f]
            out, err = f.result()
            if err: print('FAILED %s %s %s: %s' % (e['hash'], e['file'].split('/')[-1], e['stage'], err), flush=True)
            else: done.append((e, out))
            n += 1
            if n % step == 0 and n < len(futs): print('  %d of %d' % (n, len(futs)), flush=True)   # (the first build takes minutes)
    keep = {os.path.basename(out) for _, out in done}   # (older builds' outputs: another release or game version: removed)
    if not a.only:
        for f in os.listdir(os.path.join(WORK, 'out')):
            if f.endswith('.spv') and f not in keep:
                os.remove(os.path.join(WORK, 'out', f))
    os.makedirs(DEST, exist_ok=True)
    lines = ['# Z12RAYS forward shadow shaders (tools/build-forward.py): fs KIND GAMEHASH FILE | vs - GAMEHASH FILE',
             '# kinds: 0 material (translucent / planar reflection), 1 water, 2 particles (needs its vertex shader too)']
    by = {}
    for e, out in sorted(done, key=lambda x: (x[0]['kind'], x[0]['hash'])):
        fn = e['hash'] + '.spv'
        shutil.copyfile(out, os.path.join(DEST, fn + '.new')); os.replace(os.path.join(DEST, fn + '.new'), os.path.join(DEST, fn))
        st, kind = e['kind']
        lines.append('%s %s %s %s' % (st, kind if st == 'fs' else '-', e['hash'], fn))
        by[e['kind']] = by.get(e['kind'], 0) + 1
    if not a.only:
        with open(os.path.join(DEST, 'index.txt.new'), 'w', encoding='utf-8', newline='\n') as f: f.write('\n'.join(lines) + '\n')
        os.replace(os.path.join(DEST, 'index.txt.new'), os.path.join(DEST, 'index.txt'))
    names = {('fs', 0): 'materials', ('fs', 1): 'water', ('fs', 2): 'particle fragment', ('vs', 2): 'particle vertex'}
    print('built %d of %d forward shaders: %s' % (len(done), len(targets), ', '.join('%d %s' % (n, names[k]) for k, n in sorted(by.items()))), flush=True)
    return 0 if len(done) == len(targets) else 1

if __name__ == '__main__':
    sys.exit(main())
