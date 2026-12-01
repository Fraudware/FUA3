/* Adapted from raulzrrs/letsgo-recomp shaders.c, blob bd39e243363527f08bfedd2b36b63e945dfba623.
 * MIT: Copyright (c) 2026 raulzito12345rrs; portions Copyright (c) 2026 Peiikai.
 * Full license: ../../../LETsGO-FLOW-LICENSE.txt (also distributed with the candidate).
 * Algorithm retained: image-only flow, no game motion/depth inputs required.
 */
    // ---- Frame generation by optical flow (fg_method = flow: exec.c flow_*). Vectors are N's uv - N-1's, as mv.frag's.
    // The luminance of N's (r) and N-1's (g) processed images at the flow's size (~640 wide: the search reaches as far
    // in the image at 720p as at 4K), b = N's interface mask there (those pixels take no part in the matching).
    // 4 bilinear taps a pixel (a box of ~4 x 4 source pixels at 4K). a.xy = 1 / the size, a.z = 1: a mask is bound.
    if (!strcmp(name, "flow_luma.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t1;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 2) uniform sampler2D m;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
               "void main() {\n"
               "  vec2 uv = gl_FragCoord.xy * pc.a.xy, d = pc.a.xy * 0.25;\n"
               "  vec3 a = vec3(0.0), b = vec3(0.0);\n"
               "  for (int i = 0; i < 4; i++) {\n"
               "    vec2 q = uv + vec2((i & 1) != 0 ? d.x : -d.x, (i & 2) != 0 ? d.y : -d.y);\n"
               "    a += texture(t1, q).rgb; b += texture(t0, q).rgb;\n"
               "  }\n"
               "  o = vec4(lum(a * 0.25), lum(b * 0.25), pc.a.z > 0.5 ? texture(m, uv).r : 0.0, 0.0);\n"
               "}\n";
    }
    // Block matching on that luminance, one 8 x 8 block every 4 pixels (a.w: the stride): the analytic vector (the
    // motion vectors at the block's centre and corners: camera and objects) against a search around it (+-a.z pixels,
    // in steps of 2: flow_refine finds the pixel) and around no motion (the interface, still particles). The search
    // wins only clearly (its difference under 0.8 x the analytic one's, and by 0.4 % of white): flat or relit areas keep
    // the motion vectors. Out: xy = the vector (uv), zw = the analytic one at the block's centre (they differ: the
    // search replaced it). a.xy = 1 / the luminance's size, b.x = 1: motion vectors bound. (Every pixel of the search: 0.50
    // ms at 4K, the grid too small to fill the GPU; in steps of 2, 0.2.)
    // flow_refine.frag: again from the best of each block's and its 8 neighbours' results (spreading a good vector),
    // then +-1 and +-0.5 pixel around it (bilinear: sub-pixel), against the analytic vector.
    if (!strcmp(name, "flow_match.frag") || !strcmp(name, "flow_refine.frag")) {
        *stage = STAGE_FRAGMENT;
        static const char *common =
            "#version 450\n"
            "layout(set = 0, binding = 0) uniform sampler2D L;\n"
            "layout(set = 0, binding = 1) uniform sampler2D mv;\n"
            "layout(set = 0, binding = 2) uniform sampler2D F;\n"
            "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
            "layout(location = 0) out vec4 o;\n"
            "vec2 lsz;\n"
            // N's 16 samples of the block, read once (prep) for all the candidates sad() tries: the same for every one
            // (-1: the interface's, left out). Half the matching's texture reads (the phone: 3.7 ms of a frame's GPU)
            "float na[16];\n"
            "void prep(vec2 c) {\n"
            "  for (int y = 0; y < 4; y++)\n"
            "    for (int x = 0; x < 4; x++) {\n"
            "      vec4 a = texture(L, (c + vec2(float(x * 2 - 3), float(y * 2 - 3))) / lsz);\n"
            "      na[y * 4 + x] = a.b > 0.0 ? -1.0 : a.r;\n"
            "    }\n"
            "}\n"
            "float sad(vec2 c, vec2 v) {\n"
            "  float s = 0.0, n = 0.0;\n"
            "  for (int y = 0; y < 4; y++)\n"
            "    for (int x = 0; x < 4; x++) {\n"
            "      float a = na[y * 4 + x];\n"
            "      if (a < 0.0) continue;\n"
            "      vec2 q = c + vec2(float(x * 2 - 3), float(y * 2 - 3));\n"
            "      s += abs(a - texture(L, (q - v) / lsz).g); n += 1.0;\n"
            "    }\n"
            "  return n > 0.0 ? s / n : 0.0;\n"
            "}\n"
            "vec2 va_at(vec2 c) {\n"
            "  if (pc.b.x < 0.5) return vec2(0.0);\n"
            "  ivec2 ms = textureSize(mv, 0);\n"
            "  return texelFetch(mv, clamp(ivec2(c / lsz * vec2(ms)), ivec2(0), ms - 1), 0).xy * lsz;\n"
            "}\n";
        static char src[2][8192];
        int k = !strcmp(name, "flow_refine.frag");
        if (!src[k][0] && !k)
            snprintf(src[k], sizeof src[k], "%s%s", common,
                     "void main() {\n"
                     "  lsz = 1.0 / pc.a.xy;\n"
                     "  vec2 c = (floor(gl_FragCoord.xy) + 0.5) * pc.a.w;\n"
                     "  prep(c);\n"
                     "  vec2 va = va_at(c), best = va;\n"
                     "  float sa = sad(c, va), sb = sa, s;\n"
                     "  int R = int(pc.a.z);\n"
                     "  vec2 v0 = floor(va + 0.5);\n"
                     "  for (int y = -R; y <= R; y += 2)\n"
                     "    for (int x = -R; x <= R; x += 2) {\n"
                     "      vec2 v = v0 + vec2(x, y);\n"
                     "      s = sad(c, v); if (s < sb) { sb = s; best = v; }\n"
                     "    }\n"
                     "  for (int y = -1; y <= 1; y++)\n"
                     "    for (int x = -1; x <= 1; x++) { s = sad(c, vec2(x, y)); if (s < sb) { sb = s; best = vec2(x, y); } }\n"
                     "  for (int i = 0; i < 4; i++) {\n"
                     "    vec2 v = va_at(c + vec2((i & 1) != 0 ? 3.0 : -3.0, (i & 2) != 0 ? 3.0 : -3.0));\n"
                     "    s = sad(c, v); if (s < sb) { sb = s; best = v; }\n"
                     "  }\n"
                     "  bool rep = sb < sa * 0.8 - 0.004;\n"
                     "  o = vec4((rep ? best : va) / lsz, va / lsz);\n"
                     "}\n");
        else if (!src[k][0])
            snprintf(src[k], sizeof src[k], "%s%s", common,
                     "void main() {\n"
                     "  lsz = 1.0 / pc.a.xy;\n"
                     "  ivec2 g = ivec2(gl_FragCoord.xy), gs = textureSize(F, 0);\n"
                     "  vec2 c = (vec2(g) + 0.5) * pc.a.w;\n"
                     "  prep(c);\n"
                     "  vec2 va = va_at(c), best = va;\n"
                     "  float sa = sad(c, va), sb = sa, s;\n"
                     "  for (int y = -1; y <= 1; y++)\n"
                     "    for (int x = -1; x <= 1; x++) {\n"
                     "      vec2 v = texelFetch(F, clamp(g + ivec2(x, y), ivec2(0), gs - 1), 0).xy * lsz;\n"
                     "      s = sad(c, v); if (s < sb) { sb = s; best = v; }\n"
                     "    }\n"
                     "  for (int k = 0; k < 2; k++) {\n"
                     "    float h = k == 0 ? 1.0 : 0.5;\n"
                     "    vec2 b0 = best;\n"
                     "    for (int i = 0; i < 4; i++) {\n"
                     "      vec2 w = b0 + h * (i == 0 ? vec2(1.0, 0.0) : i == 1 ? vec2(-1.0, 0.0) : i == 2 ? vec2(0.0, 1.0) : vec2(0.0, -1.0));\n"
                     "      s = sad(c, w); if (s < sb) { sb = s; best = w; }\n"
                     "    }\n"
                     "  }\n"
                     "  bool rep = sb < sa * 0.8 - 0.004;\n"
                     "  o = vec4((rep ? best : va) / lsz, va / lsz);\n"
                     "}\n");
        return src[k];
    }
    // Per pixel of the luminance: where a block near it replaced its vector, the analytic vector against the four
    // nearest blocks' on the pixel's 3 x 3 (the block's vector only clearly better, as above) - only blocks whose own
    // analytic vector is the pixel's (within a pixel): the same surface. Any block, a character's pixels took the
    // ground's vector next to them where the animation fit it better locally (grass in the shorts, the background torn
    // into the arms). Out: xy = the vector (uv), w = 1: the block's. a.xy = 1 / the luminance's size, a.w = the blocks'
    // stride, b.x = 1: motion vectors.
    if (!strcmp(name, "flow_pick.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D L;\n"
               "layout(set = 0, binding = 1) uniform sampler2D mv;\n"
               "layout(set = 0, binding = 2) uniform sampler2D F;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec2 lsz;\n"
               "float err(vec2 p, vec2 v) {\n"
               "  float s = 0.0, n = 0.0;\n"
               "  for (int y = -1; y <= 1; y++)\n"
               "    for (int x = -1; x <= 1; x++) {\n"
               "      vec2 q = p + vec2(x, y);\n"
               "      vec4 a = texture(L, q / lsz);\n"
               "      if (a.b > 0.0) continue;\n"
               "      s += abs(a.r - texture(L, (q - v) / lsz).g); n += 1.0;\n"
               "    }\n"
               "  return n > 0.0 ? s / n : 0.0;\n"
               "}\n"
               "void main() {\n"
               "  lsz = 1.0 / pc.a.xy;\n"
               "  vec2 p = gl_FragCoord.xy;\n"
               "  vec2 va = vec2(0.0);\n"
               "  if (pc.b.x > 0.5) { ivec2 ms = textureSize(mv, 0); va = texelFetch(mv, clamp(ivec2(p / lsz * vec2(ms)), ivec2(0), ms - 1), 0).xy * lsz; }\n"
               "  ivec2 gs = textureSize(F, 0), g0 = ivec2(floor(p / pc.a.w - 0.5));\n"
               "  vec4 f[4];\n"
               "  bool any_rep = false;\n"
               "  for (int i = 0; i < 4; i++) {\n"
               "    f[i] = texelFetch(F, clamp(g0 + ivec2(i & 1, i >> 1), ivec2(0), gs - 1), 0);\n"
               "    bool use = f[i].xy != f[i].zw && length(f[i].zw * lsz - va) < 1.0;\n"
               "    if (!use) f[i].xy = vec2(1e6);\n"
               "    any_rep = any_rep || use;\n"
               "  }\n"
               "  if (!any_rep) { o = vec4(va / lsz, 0.0, 0.0); return; }\n"
               "  float ea = err(p, va), eb = 1e9;\n"
               "  vec2 best = va;\n"
               "  for (int i = 0; i < 4; i++) {\n"
               "    if (f[i].x > 1e5) continue;\n"
               "    vec2 v = f[i].xy * lsz; float e = err(p, v); if (e < eb) { eb = e; best = v; }\n"
               "  }\n"
               "  bool rep = eb < ea * 0.8 - 0.004;\n"
               "  o = vec4((rep ? best : va) / lsz, 0.0, rep ? 1.0 : 0.0);\n"
               "}\n";
    }
    // N's motion field at the depth's size: xy = the vector (the motion vectors', or the flow's where flow_pick took a
    // block's), z = the distance (linear depth), w = the distance in N-1 / in N (mv.frag's z; 1 for the flow's), + 16
    // where the flow's, negative where N's interface mask is set. a = P00, P11, A, B; b.x = 1: depth stored as
    // (z_ndc + 1) / 2, b.y / b.z / b.w = 1: motion vectors / depth / mask bound; c.x = 1: flow_pick's bound.
    if (!strcmp(name, "flow_field.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D mv;\n"
               "layout(set = 0, binding = 1) uniform sampler2D dep;\n"
               "layout(set = 0, binding = 2) uniform sampler2D pk;\n"
               "layout(set = 0, binding = 3) uniform sampler2D m;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; vec4 c; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float lin(float d) { return pc.a.w / ((pc.b.x > 0.5 ? d * 2.0 - 1.0 : d) + pc.a.z); }\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec2 uv = (vec2(p) + 0.5) / pc.c.zw;\n"
               "  vec4 m4 = vec4(0.0, 0.0, 1.0, 0.0);\n"
               "  if (pc.b.y > 0.5) { ivec2 ms = textureSize(mv, 0); m4 = pc.b.z < 0.5 ? texture(mv,uv) : texelFetch(mv, clamp(ivec2(uv * vec2(ms)), ivec2(0), ms - 1), 0); }\n"
               "  vec4 f = vec4(0.0);\n"
               "  if (pc.c.x > 0.5) { ivec2 ks = textureSize(pk, 0); f = texelFetch(pk, clamp(ivec2(uv * vec2(ks)), ivec2(0), ks - 1), 0); }\n"
               "  bool rep = f.w > 0.5;\n"
               "  vec2 v = rep ? f.xy : m4.xy;\n"
               "  float l = 1.0;\n"
               "  if (pc.b.z > 0.5) { ivec2 ds = textureSize(dep, 0); l = lin(texelFetch(dep, clamp(ivec2(uv * vec2(ds)), ivec2(0), ds - 1), 0).r); }\n"
               "  float r = rep || pc.b.y < 0.5 ? 1.0 : clamp(m4.z, 0.01, 15.0);\n"
               "  bool ui = pc.b.w > 0.5 && texture(m, uv).r > 0.0;\n"
               "  float w = r + (rep ? 16.0 : 0.0);\n"
               "  o = vec4(v, max(l, 1e-4), ui ? -w : w);\n"
               "}\n";
    }
    // The field dilated: xy = the vector of the nearest of each pixel's 3 x 3 (moving things keep their edges), zw =
    // of the farthest (the background's: what an uncovered pixel moves with)
    if (!strcmp(name, "flow_dilate.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D F;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), fs = textureSize(F, 0);\n"
               "  float ln = 1e30, lf = -1.0;\n"
               "  vec2 fg = vec2(0.0), bg = vec2(0.0);\n"
               "  for (int y = -1; y <= 1; y++)\n"
               "    for (int x = -1; x <= 1; x++) {\n"
               "      vec4 f = texelFetch(F, clamp(p + ivec2(x, y), ivec2(0), fs - 1), 0);\n"
               "      if (f.z < ln) { ln = f.z; fg = f.xy; }\n"
               "      if (f.z > lf) { lf = f.z; bg = f.xy; }\n"
               "    }\n"
               "  o = vec4(fg, bg);\n"
               "}\n";
    }
    // The in-between image at t (a.x, 0..1 from N-1 to N), at the processed images' size: c0 = N-1's, c1 = N's, fn = N's
    // field, dn = it dilated, fp = N-1's field, m = N's interface mask. Each pixel q: the point of N that is at q at t
    // (q + (1 - t) v(p) = p, three steps from three starts: the dilated nearest vector, the farthest one, the pixel's
    // own), each checked with its own vector (within 1.5 of the field's pixels: found); of those found, the nearest
    // (what is in front at t). One start alone (the nearest), animated limbs - whose vectors differ pixel to pixel -
    // were often not found and took the background's way. Found: N there, and N-1 where the point was (p - v) unless N-1's field shows something
    // nearer there than the point was (its distance x w: it was covered - N alone) or N-1's interface; mixed by t. Not
    // found (uncovered between t and N: covered in N): N-1 along the background's vector. Where N's mask says interface,
    // N's own pixel. Both images Catmull-Rom (5 bilinear taps, as side_resolve.frag's history): bilinear, the moved
    // images were softer than the real ones. a.y = 1: fp bound, a.z = 1: m bound, a.w = 1: the depth test on;
    // b.xy = 1 / the output's size; c.x = 1: the debug view (red: the flow's vectors, blue: N-1 alone, green: N alone).
    if (!strcmp(name, "flow_warp.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D c0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D c1;\n"
               "layout(set = 0, binding = 2) uniform sampler2D fn;\n"
               "layout(set = 0, binding = 3) uniform sampler2D dn;\n"
               "layout(set = 0, binding = 4) uniform sampler2D fp;\n"
               "layout(set = 0, binding = 5) uniform sampler2D m;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; vec4 c; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 cr(sampler2D h, vec2 uv) {\n"
               "  vec2 sz = vec2(textureSize(h, 0)), p = uv * sz, c1 = floor(p - 0.5) + 0.5, f = p - c1;\n"
               "  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
               "  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);\n"
               "  vec2 w12 = w1 + w2, t0 = (c1 - 1.0) / sz, t3 = (c1 + 2.0) / sz, t12 = (c1 + w2 / w12) / sz;\n"
               "  vec3 r = texture(h, vec2(t12.x, t0.y)).rgb * w12.x * w0.y + texture(h, vec2(t0.x, t12.y)).rgb * w0.x * w12.y\n"
               "         + texture(h, t12).rgb * w12.x * w12.y + texture(h, vec2(t3.x, t12.y)).rgb * w3.x * w12.y\n"
               "         + texture(h, vec2(t12.x, t3.y)).rgb * w12.x * w3.y;\n"
               "  float ws = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;\n"
               "  return clamp(r / ws, 0.0, 1.0);\n"
               "}\n"
               "vec4 at(sampler2D s, vec2 uv) { ivec2 z = textureSize(s, 0); return texelFetch(s, clamp(ivec2(uv * vec2(z)), ivec2(0), z - 1), 0); }\n"
               "bool inside(vec2 uv) { return all(greaterThanEqual(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0))); }\n"
               "void main() {\n"
               "  vec2 q = gl_FragCoord.xy * pc.b.xy;\n"
               "  float t = pc.a.x;\n"
               "  if (pc.a.z > 0.5 && texture(m, q).r > 0.0) { o = vec4(texelFetch(c1, ivec2(gl_FragCoord.xy), 0).rgb, 1.0); return; }\n"  // (a = 1: flow_sharp leaves it)
               "  vec2 fs = vec2(textureSize(fn, 0));\n"
               "  vec2 p = q;\n"
               "  vec4 f = vec4(0.0);\n"
               "  bool found = false;\n"
               "  vec4 d0 = at(dn, q);\n"
               "  for (int k = 0; k < 3; k++) {\n"
               "    vec2 c = q + (1.0 - t) * (k == 0 ? d0.xy : k == 1 ? d0.zw : at(fn, q).xy);\n"
               "    for (int i = 0; i < 2; i++) { vec4 d = at(dn, c); c = q + (1.0 - t) * (k == 0 ? d.xy : k == 1 ? d.zw : at(fn, c).xy); }\n"
               "    vec4 g = at(fn, c);\n"
               "    vec2 e = (q + (1.0 - t) * g.xy - c) * fs;\n"
               "    if (dot(e, e) < 2.25 && inside(c) && (!found || g.z < f.z)) { found = true; p = c; f = g; }\n"
               "  }\n"
               "  vec3 col, dbg = vec3(0.0);\n"
               "  if (found) {\n"
               "    vec2 r = p - f.xy;\n"
               "    bool ok0 = inside(r);\n"
               "    float w = abs(f.w);\n"
               "    if (w >= 16.0) { w -= 16.0; dbg.r = 1.0; }\n"
               "    if (ok0 && pc.a.y > 0.5) {\n"
               "      vec4 g = at(fp, r);\n"
               "      if (g.w < 0.0 || (pc.a.w > 0.5 && g.z < f.z * w * 0.94)) ok0 = false;\n"
               "    }\n"
               "    vec3 n1 = cr(c1, p);\n"
               "    col = ok0 ? mix(cr(c0, r), n1, t) : n1;\n"
               "    if (!ok0) dbg.g = 1.0;\n"
               "  } else {\n"
               "    vec2 vb = at(dn, q + (1.0 - t) * d0.zw).zw, r = q - t * vb;\n"
               "    bool ok0 = inside(r) && (pc.a.y < 0.5 || at(fp, r).w >= 0.0);\n"
               "    col = ok0 ? cr(c0, r) : cr(c1, q + (1.0 - t) * vb);\n"
               "    dbg.b = 1.0;\n"
               "  }\n"
               "  if (pc.c.x > 0.5) col = mix(col, dbg, 0.5 * max(dbg.r, max(dbg.g, dbg.b)));\n"
               "  o = vec4(col, 0.0);\n"
               "}\n";
    }
    // The in-between image sharpened back (a.x: the strength): mixing N-1 and N moved a fraction of a pixel apart
    // softens what both show. Unsharp on the 4 neighbours, clamped to the 3 x 3's range (no halos); the interface (alpha
    // 1, N's own) as it is.
    if (!strcmp(name, "flow_sharp.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), z = textureSize(t, 0) - 1;\n"
               "  vec4 c4 = texelFetch(t, p, 0);\n"
               "  if (c4.a > 0.5) { o = vec4(c4.rgb, 1.0); return; }\n"
               "  vec3 c = c4.rgb, mn = c, mx = c, s = vec3(0.0);\n"
               "  for (int y = -1; y <= 1; y++)\n"
               "    for (int x = -1; x <= 1; x++) {\n"
               "      if (x == 0 && y == 0) continue;\n"
               "      vec3 n = texelFetch(t, clamp(p + ivec2(x, y), ivec2(0), z), 0).rgb;\n"
               "      mn = min(mn, n); mx = max(mx, n);\n"
               "      if (x == 0 || y == 0) s += n;\n"
               "    }\n"
               "  o = vec4(clamp(c + pc.a.x * (c - s * 0.25), mn, mx), 1.0);\n"
               "}\n";
    }

