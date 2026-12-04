// The kernel's per-frame samples, read back once a slot's frame is done: the accuracy checks of Z12RAYS's lighting against the
// game's lit pixels, the terrain colour scale, the sun blocker recorder and the black box rows.
#include "rt_internal.hpp"
#include "platform.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

void solveCalibration(Host* h, Slot& s) {
    const uint32_t* cnt{static_cast<uint32_t*>(s.samples.p)};
    const uint32_t n{std::min(cnt[0], kSampleCap)};
    const float* f{reinterpret_cast<const float*>(static_cast<const char*>(s.samples.p) + 16)};
    r.calExposure = f[-3]; r.calShDc = f[-2];
    if (g.aoScreen == 2 || g.aoScreen == 4) {   // (rt_ao_screen 2 / 4: AO rays sampled at 1 pixel in 256 and those that fell back to the BVH)
        uint32_t c[4]; std::memcpy(c, f + kSampleCap * 9 + 1024 * 3 + 240, 16);
        r.aoScrRays += c[0] - s.aoCntPrev[0]; r.aoScrBvh += c[1] - s.aoCntPrev[1];
        r.aoScrWaves += c[2] - s.aoCntPrev[2]; r.aoScrWavesBvh += c[3] - s.aoCntPrev[3];
        for (int i = 0; i < 4; i++) s.aoCntPrev[i] = c[i];
    }   // samples header [1], [2]: this frame's exposure and sky SH DC (from the kernel)
    if (g.debugFlags & (32u | (1u << 28))) {   // (the AO probe: only from a slot whose frame wrote it, its point P set; the AO pass leaves some slots out)
        const float* a{f + kSampleCap * 9 + 1024 * 3};
        if ((g.debugFlags & (1u << 28)) || a[0] != 0.0f || a[1] != 0.0f || a[2] != 0.0f) {
            std::memcpy(r.aoDbg, a, sizeof r.aoDbg); std::memcpy(r.hitDbg, a + 52, sizeof r.hitDbg); std::memcpy(r.matDbg, a + 85, sizeof r.matDbg);
            std::memcpy(r.stackDbg, a + 256, sizeof r.stackDbg);   // (+1024 bytes: past the probe slot)
        }
        // (cleared once read: a slot the AO pass leaves out kept an earlier point's readings, and the probe served them for
        // other pixels, stale; the slot's frame is done and its next one not recorded yet)
        std::memset(const_cast<float*>(a), 0, 16);
    }
    if (g.debugFlags & 64u) std::memcpy(r.stackDbg, f + kSampleCap * 9 + 1024 * 3 + 256, sizeof r.stackDbg);   // (the scene view's stack probe)
    std::memcpy(r.sssrInfo, f + kSampleCap * 9 + 1024 * 3 + 16, sizeof r.sssrInfo);
    std::memcpy(r.litViewDbg, f + kSampleCap * 9 + 1024 * 3 + 64, sizeof r.litViewDbg);   // (last frame's main view, Z12RAYS_LIT_VIEW_AT: its frame and camera for the status log)
    {   // the sun pass's view check: which candidate matched (0 = the most drawn), its screen error, none matched
        uint32_t vd[4]; std::memcpy(vd, f + kSampleCap * 9 + 1024 * 3 + 228, 16);
        if (vd[2] > 0) {
            float e; std::memcpy(&e, &vd[1], 4);
            r.viewFrames++; if (vd[3] == 0) r.viewNone++; else if (vd[0] != 0) r.viewNotFirst++;
            if (vd[3] && e > r.viewWorstErr) r.viewWorstErr = e;
        }
    }
    if (g.debugFlags & 32u) std::memcpy(r.giDbg, f + kSampleCap * 9 + 1024 * 3 + 32, sizeof r.giDbg);
    if (g.debugFlags & (1u << 16)) std::memcpy(r.tmDbg, f + kSampleCap * 9 + 1024 * 3 + 96, sizeof r.tmDbg);
    if (g.debugFlags & (1u << 16)) std::memcpy(r.expSet, f + kSampleCap * 9 + 1024 * 3 + 176, sizeof r.expSet);   // (the game's exposure settings, from Z12RAYS's metering)
    if (g.debugFlags & (1u << 16)) std::memcpy(r.expDbg, f + kSampleCap * 9 + 1024 * 3 + 208, sizeof r.expDbg);
    if (g.debugFlags & (1u << 16)) std::memcpy(r.skyDbg, f + kSampleCap * 9 + 1024 * 3 + 216, sizeof r.skyDbg);   // (the sky light up/down and the sun colour, from the shade pass)   // (Z12RAYS's global exposure: metered scene, night bias)   // (the combine pass's settings)
    {   // the sun blocker recorder: fold this frame's into the window, log an impossible blocker at once, clear for the slot's next use
        uint32_t* u{const_cast<uint32_t*>(reinterpret_cast<const uint32_t*>(f + kSampleCap * 9 + 1024 * 3 + 128))};
        auto take = [&](R::SunRec& w, const uint32_t* d, uint32_t edgeBits) {
            float e; std::memcpy(&e, &edgeBits, 4);
            if (!(e > w.edge)) return;
            w.edge = e; std::memcpy(&w.t, &d[0], 4); w.prim = d[1]; w.pix = d[2]; std::memcpy(w.rec, &d[4], 16); std::memcpy(w.corners, &d[8], 32);
        };
        if (u[3]) {
            take(r.sunRecDyn, u + 8, u[0]); take(r.sunRecSta, u + 24, u[1]);
            r.sunRecBlocked += u[2]; r.sunRecTraced += u[3]; r.sunRecBigDyn += u[4]; r.sunRecSky += u[5]; r.sunRecSteps += u[6]; r.sunRecFrames++;
            const auto now{std::chrono::steady_clock::now()};
            if ((u[4] || u[5]) && now - r.sunRecLast > std::chrono::seconds(1)) {
                r.sunRecLast = now;
                const bool dyn{u[4] != 0};
                const uint32_t* d{dyn ? u + 8 : u + 24};
                float e, t, cr[8]; std::memcpy(&e, dyn ? &u[0] : &u[1], 4); std::memcpy(&t, &d[0], 4); std::memcpy(cr, &d[8], 32);
                h->log("reflections: SUN BLOCKER ANOMALY: %u px behind a vehicle triangle > 24 m, %u px behind one > 300 m (of %u traced, %u blocked); worst %s triangle %u: edge %.1f m at %.1f m, pixel %u,%u, record %08x %08x %08x %08x, corners (%.1f %.1f %.1f) (%.1f %.1f %.1f) (%.1f %.1f ..)",
                    u[4], u[5], u[3], u[2], dyn ? "vehicle" : "world", d[1], e, t, d[2] & 0xFFFF, d[2] >> 16, d[4], d[5], d[6], d[7], cr[0], cr[1], cr[2], cr[3], cr[4], cr[5], cr[6], cr[7]);
            }
        }
        {   // black box row (this slot's frame)
            R::Tele t{};
            t.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r.teleT0).count();
            t.frame = r.frameNo; t.exposure = f[-3]; t.skyDc = f[-2];
            t.traced = u[3]; t.blocked = u[2]; t.bigDyn = u[4]; t.sky = u[5];
            std::memcpy(&t.edgeDyn, &u[0], 4); std::memcpy(&t.edgeSta, &u[1], 4); std::memcpy(&t.tDyn, &u[8], 4); std::memcpy(&t.tSta, &u[24], 4);
            t.dynTris = s.dynTriCount; t.dynJobs = s.dynJobs; t.texVersion = r.texVersion; t.bindlessMoves = r.bindlessMoves; t.adopted = r.adopted;
            {   // every frame's sparse sun sample (1 px in 256): the blocked share; a jump of more than 35 % of the screen from one
                // frame to the next is whole-screen sun flicker: logged with what the frame knew, and the black box dumped
                const uint32_t st{u[44]}, sb{u[45]}, sf{u[46]};
                t.sunShare = st ? float(sb) / float(st) : -1.0f; t.sunFar = sb ? float(sf) / float(sb) : 0.0f;
                if (st > 500 && r.sunSharePrev >= 0 && std::fabs(t.sunShare - r.sunSharePrev) > 0.35f) {
                    r.sunFlickers++;
                    const auto nowF{std::chrono::steady_clock::now()};
                    if (nowF - r.sunFlickerLog > std::chrono::seconds(1)) {
                        r.sunFlickerLog = nowF;
                        uint32_t vd[4]; std::memcpy(vd, f + kSampleCap * 9 + 1024 * 3 + 228, 16); float ve; std::memcpy(&ve, &vd[1], 4);
                        h->log("reflections: SUN FLICKER frame %u: blocked share %.2f -> %.2f (of %u samples; blocked past 100 m %.0f%%, within 10 m %.0f%%); view check: candidate %u of %u, error %.4f, %s; static scene stage %u, props %zu, dynamic tris %u",
                            r.frameNo, r.sunSharePrev, t.sunShare, st, 100.0f * t.sunFar, sb ? 100.0f * float(u[47]) / float(sb) : 0.0f, vd[0], vd[2], ve, vd[3] ? "matched" : "none matched",
                            unsigned(r.snapState), r.propsInScene.size(), s.dynTriCount);
                        if (r.teleReason.empty()) r.teleReason = "sun flicker";
                    }
                }
                if (st > 500) r.sunSharePrev = t.sunShare;
            }
            if (r.tele.size() < R::kTeleRows) r.tele.push_back(t); else r.tele[r.teleNext] = t;
            r.teleNext = (r.teleNext + 1) % R::kTeleRows;
            if ((u[4] || u[5]) && r.teleReason.empty()) r.teleReason = "sun blocker anomaly";
        }
        r.sunRecCls[0] += u[40]; r.sunRecCls[1] += u[41]; r.sunRecCls[2] += u[42]; r.sunRecCls[3] += u[43];   // (blocked pixels by blocker distance)
        std::memset(u, 0, 48 * 4);   // (+ the sparse sun sample: 44 traced, 45 blocked, 46 past 100 m, 47 within 10 m)
    }
    teleMaybeDump(h);
    if ((g.debugFlags & (1u << 29)) && !(g.debugFlags & 32u)) {   // (bit 29: the probe (or, without bit 28, the first overhead hit on the car) every frame it hits)
        const float* a{f + kSampleCap * 9 + 1024 * 3};
        const float* m{a + 32};
        const uint32_t* u{reinterpret_cast<const uint32_t*>(m + 12)};
        static uint32_t lastF{UINT32_MAX};
        if (a[3] > 0 && u[3] != lastF) {
            lastF = u[3];
            const float e1[3]{a[4] - a[12], a[5] - a[13], a[6] - a[14]};
            h->log("probe hit f%u (origin alpha %.5f): t %.2f %s cat %u tri (%.1f %.1f %.1f) edge %.2f | albedo %.3f %.3f %.3f kind %.0f opacity %.2f rough %.2f emis %.2f %.2f %.2f | dir %.2f %.2f %.2f | rec %08x %08x %08x",
                u[3], a[50], a[3], a[7] > 0.5f ? "dyn" : "static", unsigned(a[15]), a[4], a[5], a[6], std::sqrt(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]),
                m[0], m[1], m[2], m[3], m[7], m[11], m[8], m[9], m[10], m[4], m[5], m[6], u[0], u[1], u[2]);
        }
    }
    {   // local-light check samples (header [3]): least-squares ratio of the lit pixel's local part to Z12RAYS's local term
        const uint32_t nl{std::min(cnt[3], 1024u)};
        const float* lf{f + kSampleCap * 9};
        for (uint32_t i = 0; i < nl; i++) {
            const double a{lf[i * 3]}, b{lf[i * 3 + 1]};
            uint32_t kind; std::memcpy(&kind, &lf[i * 3 + 2], 4);
            if (!std::isfinite(a) || !std::isfinite(b) || a == 0) continue;
            if (a < 0) { if (r.emisRatio.size() < 50000) r.emisRatio.push_back(float(b / -a)); continue; }   // emission check
            r.locAA += a * a; r.locAB += a * b; r.locN++;
            if (r.locRatio.size() < 50000) { r.locRatio.push_back(float(b / a)); r.locLum.push_back(float(a)); }
            if (kind < 16 && r.locKind[kind].size() < 20000) r.locKind[kind].push_back(float(b / a));
        }
    }
    if (n < 64) return;
    // accuracy check (nothing is fitted: the kernel lights hits with the engine's own constants): the game's lit pixel
    // over Z12RAYS's model of the same point, for hits in sky light only (expected a little under 1: the game's AO) and hits
    // the sun dominates (expected ~1; cloud shadows and the shadow-map/ray-traced shadow difference spread it)
    const double e{std::isfinite(r.calExposure) && r.calExposure > 0 ? double(r.calExposure) : 1.0};
    static FILE* df{nullptr};
    static size_t dn{0};
    if (!(g.debugFlags & 512u) && df) { fclose(df); df = nullptr; }
    if (g.debugFlags & 512u) {   // (debug: raw samples, sun rgb, sky rgb, lit rgb (kind in blue's low bits), exposure, to ~/.cache/z12rays-cal.bin; a new file each time the flag is set)
        if (!df) { dn = 0; df = z12rays::plat::fopen(h->cacheDir + "/../z12rays-cal.bin", "wb"); }
        if (df && dn < 400000) {
            for (uint32_t i = 0; i < n; i++) { float v[10]; std::memcpy(v, f + i * 9, 36); v[9] = float(e); fwrite(v, 4, 10, df); }
            dn += n; fflush(df);
        }
    }
    uint32_t nAll{0}, nSunDom{0};
    for (uint32_t i = 0; i < n; i++) {
        const float* p{f + i * 9};
        double a{0}, b{0}, hh{0};
        for (int ch = 0; ch < 3; ch++) { a += p[ch]; b += p[3 + ch]; hh += p[6 + ch]; }
        if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(hh) || b <= 0 || hh < 0) continue;
        const double model{(a + b) / 3.14159265};
        if (a < 1e-4 * b) { if (r.chkSky.size() < 20000) r.chkSky.push_back(float(hh / model)); }
        else if (a > 3 * b && r.chkSun.size() < 20000) r.chkSun.push_back(float(hh / model));
        nAll++; if (a > 3 * b) nSunDom++;
        uint32_t kb; std::memcpy(&kb, &p[8], 4);
        if ((a < 1e-4 * b || a > 3 * b) && r.chkKind[kb & 15u].size() < 4096) r.chkKind[kb & 15u].push_back(float(hh / model));   // (by material kind)
        // terrain without a colour map; only where the model plausibly explains the pixel (at night street lamps light what the
        // sun and sky model can't, and the scale must hold rather than chase them)
        if ((kb & 3u) == 3u && model > 0 && hh > 0.05 * model && hh < 20 * model && r.chkTer.size() < 4096) r.chkTer.push_back(float(hh / model));
    }
    // terrain without its material maps gets a fixed colour: scale it to what the game shows (the median of lit / model over
    // those hits, ~0.5 % a frame in log space; the model is linear in the albedo, so this has one fixed point)
    if (nSunDom * 5 < nAll) r.chkTer.clear();   // (daylight only: by night the scale holds)
    if (r.chkTer.size() >= 256) {
        const size_t mi{r.chkTer.size() / 2};
        std::nth_element(r.chkTer.begin(), r.chkTer.begin() + mi, r.chkTer.end());
        const double med{double(r.chkTer[mi])};
        r.terScale = float(std::clamp(r.terScale * std::pow(med, 0.005), 0.15, 3.0));
        r.chkTer.clear();
    }
}

}   // namespace z12rays::rtmod
