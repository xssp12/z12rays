// Z12RAYS RT module: the road layer (RoadPiece in rt_internal.hpp): road surfaces the game drew since the last static plan that the
// live static scene lacks, picked from the frames between plans, decoded into the live scene's spare triangles and built into a
// small BLAS of their own (the TLAS's last instance, static to the kernels).
#include "rt_internal.hpp"
#include <map>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

constexpr uint32_t kRoadCaptureEvery{6};   // frames between looks at a frame's road decals (a piece stays in view for many)
constexpr uint32_t kRoadBuildEvery{60};    // frames between road layer builds at least (about one a second while new pieces come;
                                           // a piece is drawn ~50-200 m ahead and reaches the mirrors' view seconds later)
// (its BLAS built for speed: rebuilt every second or so while driving; the trace cost of a few hundred thousand road triangles
// barely changes, the build's GPU time halves)
constexpr VkBuildAccelerationStructureFlagsKHR kRoadBlasFlags{VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR};

uint64_t roadKey(const Job& j) {
    const uint64_t k[8]{ j.vtxAddr, j.vtx2Addr, j.indexAddr, j.nrmAddr, j.uvAddr, (uint64_t(j.firstIndex) << 32) | j.indexCount,
        (uint64_t(uint32_t(j.vertexOffset)) << 32) | j.instanceCount, j.firstInstance };
    return fnvHash(k, sizeof k);
}

// the known orders a frame's sequence keeps as anchors: the run of them that rises along it (strictly) with the most weight (w,
// per entry: anchorWeights). One that contradicts the frame (an earlier plan's order for pieces the game now draws the other way
// round) is numbered afresh between the anchors, as a new piece: kept, a wrong order stayed for good, and the dark asphalt lay
// over the light patch the game draws on it in every later plan. best[i] = w[i] + the best of the earlier entries with a smaller
// value (a Fenwick tree of prefix maxima over the values' ranks)
std::vector<char> orderAnchors(const std::vector<double>& v, const std::vector<char>& has, const std::vector<double>& w) {
    std::vector<char> keep(v.size(), 0);
    std::vector<double> vals;
    for (size_t i = 0; i < v.size(); i++) if (has[i]) vals.push_back(v[i]);
    std::sort(vals.begin(), vals.end());
    vals.erase(std::unique(vals.begin(), vals.end()), vals.end());
    std::vector<std::pair<double, size_t>> fen(vals.size() + 1, { 0.0, SIZE_MAX });
    std::vector<size_t> prev(v.size(), SIZE_MAX);
    double top{0.0}; size_t topI{SIZE_MAX};
    for (size_t i = 0; i < v.size(); i++) {
        if (!has[i]) continue;
        const size_t rk{size_t(std::lower_bound(vals.begin(), vals.end(), v[i]) - vals.begin())};   // (0-based: ranks below it are 1..rk)
        std::pair<double, size_t> q{ 0.0, SIZE_MAX };
        for (size_t k = rk; k > 0; k -= k & (~k + 1)) if (fen[k].first > q.first) q = fen[k];
        const double b{w[i] + q.first};
        prev[i] = q.second;
        for (size_t k = rk + 1; k < fen.size(); k += k & (~k + 1)) if (b > fen[k].first) fen[k] = { b, i };
        if (b > top) { top = b; topI = i; }
    }
    for (size_t i = topI; i != SIZE_MAX; i = prev[i]) keep[i] = 1;
    return keep;
}
// the anchors' weights for a frame's sequence (keys in order): a piece the main pass drew outweighs every piece only other
// passes drew together. The main pass's order holds still from frame to frame (paused: no pair the other way round); a piece
// only other passes drew (the mirror camera's, the reflection faces': each frame another subset) goes in after its nearest
// predecessor there, a place that moves with them, and 15-30 % of the known orders a frame met fell, main pass pieces among
// them, in favour of a longer run of such places. A plan then placed those main pass pieces afresh from the guess
std::vector<double> anchorWeights(const std::vector<uint64_t>& seqKeys, const RoadSeqDiag& dg) {
    const std::unordered_set<uint64_t> inMain(dg.mainKeys.begin(), dg.mainKeys.end());
    std::vector<double> w(seqKeys.size(), 1.0);
    for (size_t i = 0; i < seqKeys.size(); i++) if (inMain.count(seqKeys[i])) w[i] = double(seqKeys.size() + 1);
    return w;
}
// a frame's road pieces in the game's layering order, one job index per piece. The pieces are drawn in several render passes:
// the one that draws the most of them (the main view) gives the order, each piece at its last draw there, its colour draw (the
// G-buffer pre-pass draws them first, ~4 % of pairs in another order, and its order does not decide what shows); pieces only
// other passes drew (another view, a capture pass) go in after their nearest predecessor there. The pieces' first draws in
// the frame, as before, put every piece only the main view drew above all those an earlier pass drew too: a dark asphalt
// piece over the concrete and the hatching drawn on it, a wide dark band in the traced scene where the game shows concrete
std::vector<size_t> roadSequence(const JobSet& js, RoadSeqDiag* diag) {
    std::map<uint64_t, std::vector<size_t>> perPass;
    std::vector<uint64_t> passes;
    for (size_t i = 0; i < js.jobs.size(); i++) {
        const Job& jb{js.jobs[i]};
        if (jb.mode != 1 || jb.posFormat != 2) continue;
        const uint64_t pass{i < js.jobCam.size() ? js.jobCam[i] : 0};
        auto [it, fresh] {perPass.try_emplace(pass)};
        if (fresh) passes.push_back(pass);
        it->second.push_back(i);
    }
    auto lastDraws = [&](const std::vector<size_t>& v) {   // (a pass's pieces at their last draw in it, in that order)
        std::unordered_map<uint64_t, size_t> last;
        for (size_t n = 0; n < v.size(); n++) last[roadKey(js.jobs[v[n]])] = n;
        std::vector<size_t> u;
        for (size_t n = 0; n < v.size(); n++) if (last[roadKey(js.jobs[v[n]])] == n) u.push_back(v[n]);
        return u;
    };
    std::vector<std::vector<size_t>> per;
    size_t main{0};
    for (size_t p = 0; p < passes.size(); p++) {
        per.push_back(lastDraws(perPass[passes[p]]));
        if (per.back().size() > per[main].size()) main = p;
    }
    if (diag && !per.empty()) {
        diag->mainCam = passes[main]; diag->main = main;
        for (const auto& v : per) {
            diag->passKeys.emplace_back();
            for (const size_t j : v) diag->passKeys.back().push_back(roadKey(js.jobs[j]));
        }
        diag->mainKeys = diag->passKeys[main];
    }
    struct Item { double pos; size_t n, job; };
    std::vector<Item> items;
    std::unordered_map<uint64_t, double> pos;
    if (!per.empty()) for (size_t n = 0; n < per[main].size(); n++) { pos[roadKey(js.jobs[per[main][n]])] = double(n); items.push_back({ double(n), items.size(), per[main][n] }); }
    for (size_t p = 0; p < per.size(); p++) {
        if (p == main) continue;
        double prev{-1.0};
        uint32_t run{0};
        for (size_t job : per[p]) {
            const uint64_t k{roadKey(js.jobs[job])};
            if (const auto it{pos.find(k)}; it != pos.end()) { prev = it->second; run = 0; continue; }
            const double ps{prev + 1e-4 * double(++run)};
            pos[k] = ps;
            items.push_back({ ps, items.size(), job });
        }
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.pos != b.pos ? a.pos < b.pos : a.n < b.n; });
    std::vector<size_t> out;
    out.reserve(items.size());
    for (const Item& it : items) out.push_back(it.job);
    return out;
}

static void retirePool(RoadPool& pl) {   // (frames in flight may still shade road layer records from it, or copy into it)
    if (!pl.buf.b) return;
    StaticScene old; old.snap = pl.buf;
    r.retired.push_back({ r.frameNo + kSlots + 1, old });
    pl.buf = {};
}

static void leaveTlas() {
    if (r.roadLive >= 0) r.roadBusyUntil[r.roadLive] = r.frameNo + kSlots + 1;
    r.roadLive = -1; r.roadLiveTris = 0; r.roadLivePieces = 0;
}

// (rt_status_log) the frame's road layering order (roadSequence) against the one its draws in arrival order give: the order the
// module saw before the core put each frame's draws in GPU order (Draw::arrival; flushDraws appended them in hash-map order).
// Under c.mu
static void roadOrderCheck(Core& c, const std::vector<Draw>& draws, const JobSet& js) {
    auto keys = [](const JobSet& s) {
        std::vector<uint64_t> out;
        std::unordered_set<uint64_t> in;
        for (const size_t i : roadSequence(s)) { const uint64_t k{roadKey(s.jobs[i])}; if (in.insert(k).second) out.push_back(k); }
        return out;
    };
    for (size_t i = 0; i < js.jobs.size(); i++) if (js.jobs[i].mode == 1 && js.jobs[i].posFormat == 2) r.roadMatOf[roadKey(js.jobs[i])] = js.jobs[i].matAddr;
    if (r.roadMatOf.size() > 200000) r.roadMatOf.clear();
    // pairs of the pieces in both orders the other way round in y (same: of them, those whose pieces share their material)
    auto inversions = [](const std::vector<uint64_t>& x, const std::vector<uint64_t>& y, uint64_t* pairs, uint64_t* same = nullptr) {
        std::unordered_map<uint64_t, uint32_t> py;
        for (size_t i = 0; i < y.size(); i++) py[y[i]] = uint32_t(i);
        std::vector<uint32_t> p;
        std::vector<uint64_t> m;
        for (const uint64_t k : x) if (const auto it{py.find(k)}; it != py.end()) {
            p.push_back(it->second);
            const auto mi{r.roadMatOf.find(k)}; m.push_back(mi == r.roadMatOf.end() ? 0 : mi->second);
        }
        uint64_t inv{0};
        for (size_t i = 0; i < p.size(); i++) for (size_t j = i + 1; j < p.size(); j++) if (p[i] > p[j]) { inv++; if (same && m[i] == m[j] && m[i]) (*same)++; }
        if (pairs) *pairs += uint64_t(p.size()) * (p.size() - 1) / 2;
        return std::pair{ inv, p.size() };
    };
    bool moved{false};
    for (size_t i = 0; i < draws.size() && !moved; i++) moved = draws[i].arrival != i;
    r.roadOrdChecks++;
    RoadSeqDiag dg;
    roadSequence(js, &dg);
    std::unordered_set<uint64_t> inMain(dg.mainKeys.begin(), dg.mainKeys.end()), sideOnly;
    {   // by view: the main pass's own order, the other passes' against it, the pieces only they drew
        if (!r.roadPrevMain.empty()) r.roadMainFlip += inversions(r.roadPrevMain, dg.mainKeys, &r.roadMainPairs, &r.roadMainSame).first;
        for (size_t p = 0; p < dg.passKeys.size(); p++) {
            if (p == dg.main) continue;
            r.roadCrossFlip += inversions(dg.passKeys[p], dg.mainKeys, &r.roadCrossPairs, &r.roadCrossSame).first;
            for (const uint64_t k : dg.passKeys[p]) if (!inMain.count(k)) sideOnly.insert(k);
        }
        r.roadSideOnly += sideOnly.size();
        r.roadPassN += dg.passKeys.size();
        for (const uint64_t k : sideOnly) r.roadSideChange += r.roadPrevMainSet.count(k);
        for (const uint64_t k : dg.mainKeys) r.roadSideChange += r.roadPrevSide.count(k);
    }
    const std::vector<uint64_t> a{keys(js)};
    std::vector<uint64_t> b{a};
    if (moved) {
        std::vector<Draw> arr(draws.size());
        for (const Draw& d : draws) { if (d.arrival >= arr.size()) return; arr[d.arrival] = d; }
        b = keys(buildJobs(c, arr, false, true));
        const auto [inv, n] {inversions(a, b, nullptr)};
        r.roadOrdPieces += n; r.roadOrdPairs += inv;
        if (inv) r.roadOrdDiffer++;
    }
    if (!r.roadPrevGpu.empty()) {   // (against the last capture: the same pairs in both orders where the pieces match)
        uint64_t pairs{0};
        r.roadStabGpu += inversions(r.roadPrevGpu, a, &pairs, &r.roadWholeSame).first;
        r.roadStabArr += inversions(r.roadPrevArr, b, nullptr).first;
        r.roadStabPairs += pairs;
        if (r.roadFlipSample.empty()) {   // (one flipped pair: where each piece came from, now and in the last capture)
            std::unordered_map<uint64_t, uint32_t> pp;
            for (size_t i = 0; i < r.roadPrevGpu.size(); i++) pp[r.roadPrevGpu[i]] = uint32_t(i);
            auto from = [&](uint64_t k) {
                std::string s{inMain.count(k) ? "main" : "side"};
                for (size_t p = 0; p < dg.passKeys.size(); p++) {
                    const auto& v{dg.passKeys[p]}; const auto it{std::find(v.begin(), v.end(), k)};
                    if (it != v.end()) s += " p" + std::to_string(p) + (p == dg.main ? "*" : "") + "@" + std::to_string(it - v.begin()) + "/" + std::to_string(v.size());
                }
                s += r.roadPrevMainSet.count(k) ? ", before main" : r.roadPrevSide.count(k) ? ", before side" : ", before -";
                return s;
            };
            for (size_t i = 0; i < a.size() && r.roadFlipSample.empty(); i++)
                for (size_t j = i + 1; j < a.size() && j < i + 200; j++) {
                    const auto ai{pp.find(a[i])}, aj{pp.find(a[j])};
                    if (ai == pp.end() || aj == pp.end() || ai->second < aj->second) continue;
                    r.roadFlipSample = "now " + std::to_string(i) + " / " + std::to_string(j) + ", before " + std::to_string(ai->second) + " / " + std::to_string(aj->second) +
                        ": [" + from(a[i]) + "] [" + from(a[j]) + "]";
                    break;
                }
        }
    }
    r.roadPrevGpu = a; r.roadPrevArr = b;
    r.roadPrevMain = dg.mainKeys; r.roadPrevMainSet = std::move(inMain); r.roadPrevSide = std::move(sideOnly);
}

// the frame's road decal draws (the last finished frame's, recorded whatever the capture filter: their pipelines are class 1):
// pieces neither the live scene nor the pool has join the pool, their per-frame inputs copied in the next game frame (roadCopies)
void roadCapture(Host* h, std::vector<Draw>& draws) {
    if (!g.roadLayer || !r.ready || !r.rfence || r.roadRemapBase == UINT32_MAX || !r.stat.roadHalf) return;
    if (r.frameNo - r.roadLastCapture < kRoadCaptureEvery) return;
    r.roadLastCapture = r.frameNo;
    Core& c{*h->core};
    sortDraws(draws);   // (the layering order: the order the GPU drew them in)
    std::lock_guard lk{c.mu};
    const JobSet js{buildJobs(c, draws, false, true)};
    if (js.jobs.empty() || js.srcs.size() != js.jobs.size()) return;
    if (g.statusLog) roadOrderCheck(c, draws, js);
    // the order: the frame's pieces in the game's layering order (roadSequence); the known ones' orders (the live scene's, the pool's) bound the new ones between
    // them, as the plan numbers its new pieces (planSnapshot)
    std::unordered_map<uint64_t, uint32_t> known;
    for (const Carry& cr : r.carry) known.emplace(cr.key, cr.order);
    for (const RoadPiece& rp : r.road) known.emplace(rp.c.key, rp.c.order);
    struct Seq { size_t i; uint64_t key; int64_t order; };
    std::vector<Seq> seq;
    std::unordered_set<uint64_t> inSeq;
    int64_t maxKnown{-1};
    for (const auto& [k, o] : known) maxKnown = std::max<int64_t>(maxKnown, o);
    RoadSeqDiag dg;   // (which pieces the main pass drew: the anchors' weights)
    for (const size_t i : roadSequence(js, &dg)) {   // (the game's layering order, roadSequence)
        const Job& j{js.jobs[i]};
        const uint64_t key{roadKey(j)};
        if (!inSeq.insert(key).second) continue;
        const auto it{known.find(key)};
        seq.push_back({ i, key, it == known.end() ? -1 : int64_t(it->second) });
    }
    {   // known orders against this frame's: the rising run with the most weight stays (orderAnchors, anchorWeights)
        std::vector<double> v(seq.size()); std::vector<char> has(seq.size());
        for (size_t k = 0; k < seq.size(); k++) { v[k] = double(seq[k].order); has[k] = seq[k].order >= 0; }
        std::vector<uint64_t> seqKeys(seq.size());
        for (size_t k = 0; k < seq.size(); k++) seqKeys[k] = seq[k].key;
        const std::vector<double> wt{anchorWeights(seqKeys, dg)};
        const std::vector<char> keep{orderAnchors(v, has, wt)};
        std::unordered_map<int64_t, uint32_t> valN;
        const std::unordered_set<uint64_t> inMain(dg.mainKeys.begin(), dg.mainKeys.end());
        if (g.statusLog) for (size_t k = 0; k < seq.size(); k++) if (has[k]) valN[seq[k].order]++;
        for (size_t k = 0; k < seq.size(); k++) {
            r.roadKnownN += has[k];
            if (!has[k] || keep[k]) continue;
            r.roadContra++;
            if (g.statusLog) (valN[seq[k].order] > 1 ? r.roadContraTie : inMain.count(seq[k].key) ? r.roadContraMain : r.roadContraSide)++;
            seq[k].order = -1;
        }
    }
    for (size_t a = 0; a < seq.size();) {   // each run of new pieces between known neighbours
        if (seq[a].order >= 0) { a++; continue; }
        size_t b{a};
        while (b < seq.size() && seq[b].order < 0) b++;
        const int64_t lo{a > 0 ? seq[a - 1].order : -1}, hi{b < seq.size() ? seq[b].order : -1};
        const int64_t m{int64_t(b - a)};
        for (int64_t k = 0; k < m; k++) {
            int64_t o;
            if (lo >= 0 && hi > lo + m) o = lo + (hi - lo) * (k + 1) / (m + 1);
            else if (lo >= 0) o = lo + 1 + k;
            else if (hi >= 0) o = std::max<int64_t>(0, hi - (m - k));
            else o = maxKnown + int64_t(kOrderStep) * (k + 1);   // (none known in this frame: above the rest, recorded order among themselves)
            seq[a + size_t(k)].order = o;
        }
        a = b;
    }
    // new pieces: the plan's carry rules (classic material, its inputs readable), their inputs into the newest pool buffer
    RoadPool* pl{nullptr};
    uint32_t tag{0};   // (the copy batch that brings a piece's inputs: the latest of its three; inputs shared with earlier pieces may
                       // have come with an earlier batch)
    auto put = [&](VkBuffer src, uint64_t addr, VkDeviceSize n, uint64_t& out) -> bool {
        const auto bi{c.buffers.find(src)};
        if (!src || !addr || bi == c.buffers.end() || !bi->second.addr || addr < bi->second.addr) return false;
        const VkDeviceSize off{addr - bi->second.addr};
        if (off >= bi->second.size) return false;
        n = std::min<VkDeviceSize>(n, bi->second.size - off);
        if (n < 64) return false;
        if (auto it{pl->at.find({ src, off })}; it != pl->at.end()) { out = it->second.first; tag = std::max(tag, it->second.second); return true; }
        const VkDeviceSize dst{(pl->used + 255) & ~VkDeviceSize(255)};
        if (dst + n > pl->buf.size) return false;
        pl->used = dst + n;
        pl->at.emplace(std::make_pair(src, off), std::make_pair(dst, r.roadTag + 1));
        r.roadPend[{ src, pl->buf.b }].push_back({ off, dst, n });
        tag = r.roadTag + 1;
        out = dst;
        return true;
    };
    uint32_t added{0};
    for (const Seq& sq : seq) {
        if (known.count(sq.key) || r.carryKeys.count(sq.key) || r.roadKeys.count(sq.key)) continue;
        if (r.road.size() >= kRoadPieces) break;
        const Job& j{js.jobs[sq.i]};
        const JobSrc& s{js.srcs[sq.i]};
        if (j.kind != 0 || j.matRef != 0xFFFFFFFEu || !j.objAddr || !j.primAddr || !j.matAddr) continue;
        const uint32_t tris{j.indexCount / 3 * std::clamp(j.instanceCount, 1u, 4096u)};
        if (!tris || tris > r.stat.roadHalf) continue;
        RoadPiece rp;
        bool ok{true};
        const VkBuffer bufs[5]{ s.index, s.vb[0], s.vb[1], s.vb[2], s.vb[3] };
        for (int k = 0; k < 5 && ok; k++) {
            if (!bufs[k]) continue;
            const auto bi{c.buffers.find(bufs[k])};
            ok = bi != c.buffers.end() && bi->second.addr;
            if (ok) { rp.c.bufs[k] = bufs[k]; rp.c.addrs[k] = bi->second.addr; rp.c.sizes[k] = bi->second.size; }
        }
        if (!ok) continue;
        if (!pl) {
            if (r.roadPools.empty() || r.roadPools.back().gen != r.roadGen) {
                RoadPool np; np.gen = r.roadGen;
                if (!makeBuf(h, np.buf, kRoadPoolBytes, 0, true)) return;
                r.roadPools.push_back(std::move(np));
            }
            pl = &r.roadPools.back();
        }
        uint64_t o{0}, p{0}, m{0};
        tag = 0;
        if (!put(s.obj, j.objAddr, 128, o) || !put(s.prim, j.primAddr, 64, p) || !put(s.mat, j.matAddr, matBytes(j), m)) continue;
        rp.c.job = j; rp.c.objOff = o; rp.c.primOff = p; rp.c.matOff = m; rp.c.key = sq.key; rp.c.tex = s.tex; rp.c.texSrc = s.texSrc; rp.c.seenEye = r.eye;
        for (uint32_t e = 0; e < 32; e++) if (const auto vi{c.views.find(s.tex[e])}; s.tex[e] && vi != c.views.end()) rp.c.texFmt[e] = vi->second.format;
        rp.c.order = uint32_t(std::clamp<int64_t>(sq.order, 0, int64_t(1) << 29));
        rp.gen = pl->gen; rp.tag = tag; rp.tris = tris; rp.src = { s.obj, s.prim, s.mat };
        r.road.push_back(rp);
        r.roadKeys.insert(sq.key);
        added++;
    }
    if (added) { r.roadCaptured += added; r.roadDirty = true; }
}

// inside the game's frame (beforeSssr, before a plan's own copies, which may carry these pieces): the new pieces' inputs from the
// game's buffers into the pool, then the flag (the road layer decodes a piece once its copy is done)
void roadCopies(Host* h, VkCommandBuffer cb) {
    if (r.roadPend.empty() || !r.copy || !r.fill || !r.roadFlag.b) return;
    std::unordered_set<VkBuffer> gone;
    std::vector<std::pair<std::pair<VkBuffer, VkBuffer>, std::vector<VkBufferCopy>>> go;
    {
        std::lock_guard lk{h->core->mu};
        for (auto& [k, cps] : r.roadPend) {
            bool own{false};
            for (const RoadPool& q : r.roadPools) own |= q.buf.b == k.second;
            if (!own) continue;   // (its generation left with a scene swap: its pieces went with it)
            const auto bi{h->core->buffers.find(k.first)};
            if (bi == h->core->buffers.end()) { gone.insert(k.first); continue; }
            std::vector<VkBufferCopy> v;
            for (const VkBufferCopy& cp : cps) { if (cp.srcOffset + cp.size <= bi->second.size) v.push_back(cp); else gone.insert(k.first); }
            if (!v.empty()) go.push_back({ k, std::move(v) });
        }
    }
    r.roadPend.clear();
    barrier(h, cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (auto& [k, v] : go) r.copy(cb, k.first, k.second, uint32_t(v.size()), v.data());
    barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    r.fill(cb, r.roadFlag.b, 0, 4, ++r.roadTag);
    if (!gone.empty()) {   // (a source went since the capture: those pieces' inputs are incomplete)
        const size_t n0{r.road.size()};
        std::erase_if(r.road, [&](const RoadPiece& rp) {
            const bool bad{rp.tag == r.roadTag && (gone.count(rp.src[0]) || gone.count(rp.src[1]) || gone.count(rp.src[2]))};
            if (bad) r.roadKeys.erase(rp.c.key);
            return bad;
        });
        r.roadDropped += uint32_t(n0 - r.road.size());
        // and the pools forget those buffers' copies: a buffer the game creates later can get the same handle, and a piece reading
        // an input at the same offset would take this copy, never written, as done (garbage transform or material)
        for (RoadPool& pl : r.roadPools) std::erase_if(pl.at, [&](const auto& e) { return gone.count(e.first.first) != 0; });
    }
}

// at the present: a finished build goes into the TLAS (if its scene is still the live one); a new build when pieces came, into
// the half no frame in flight traces: the pool's pieces nearest first, decoded into it, its BLAS built, all on Z12RAYS's queue
void roadStep(Host* h) {
    if (!r.rfence) return;
    DeviceData& d{*h->d};
    if (r.roadBuilding >= 0) {
        if (d.WaitForFences(d.device, 1, &r.rfence, VK_TRUE, 0) != VK_SUCCESS) return;
        d.ResetFences(d.device, 1, &r.rfence);
        uint64_t t[6]{};
        if (r.rqp && d.GetQueryPoolResults(d.device, r.rqp, 0, 3, sizeof t, t, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS
                && t[1] && t[3] && t[5] && t[4] >= t[0] && t[2] >= t[0]) {
            const double ms{double(t[4] - t[0]) * r.tsPeriod / 1e6};
            r.roadMsMax = std::max(r.roadMsMax, ms); r.roadMsSum += ms; r.roadDecMs += double(t[2] - t[0]) * r.tsPeriod / 1e6; r.roadMsN++;
        }
        const int b{r.roadBuilding};
        r.roadBuilding = -1;
        if (r.roadPos.p && !r.roadBuildKeys.empty()) {   // (its pieces' sample points: where each one is)
            std::unordered_map<uint64_t, size_t> at;
            for (size_t i = 0; i < r.road.size(); i++) at.emplace(r.road[i].c.key, i);
            const float* pp{static_cast<const float*>(r.roadPos.p)};
            for (size_t n = 0; n < r.roadBuildKeys.size(); n++) {
                const auto it{at.find(r.roadBuildKeys[n])};
                if (it == at.end()) continue;
                RoadPiece& rp{r.road[it->second]};
                for (int k = 0; k < 3; k++) for (int a = 0; a < 3; a++) rp.pos[k][a] = pp[(n * 3 + k) * 4 + a];
                rp.hasPos = std::isfinite(rp.pos[0][0]) && std::isfinite(rp.pos[2][1]);
            }
            r.roadBuildKeys.clear();
        }
        if (r.roadBuildGen == r.statGen && g.roadLayer) {
            if (r.roadLive >= 0 && r.roadLive != b) r.roadBusyUntil[r.roadLive] = r.frameNo + kSlots + 1;
            r.roadLive = b; r.roadLiveTris = r.roadBuildTris; r.roadLivePieces = r.roadBuildPieces;
        } else r.roadStale++;   // (built into a scene that has gone since)
    }
    if (r.roadFlag.p) r.roadTagDone = static_cast<const uint32_t*>(r.roadFlag.p)[0];
    if (!g.roadLayer) { leaveTlas(); r.roadDirty = !r.road.empty(); return; }   // (switched back on: built again at once)
    if (!r.ready || !r.stat.tris.b || !r.stat.recs.b || !r.stat.roadHalf || r.roadRemapBase == UINT32_MAX || !r.remapBuf.p || !r.roadJobs.p) return;
    if (!r.roadDirty || r.frameNo - r.roadLastBuild < kRoadBuildEvery) return;
    const int H{r.roadLive == 0 ? 1 : 0};
    if (r.frameNo <= r.roadBusyUntil[H]) return;
    Core& c{*h->core};
    const float rr{sceneRadius() * sceneRadius()};
    std::vector<std::pair<float, uint32_t>> cand;
    bool waiting{false};
    std::unordered_map<VkImageView, uint32_t> slotOf;
    for (size_t i = 0; i < r.texViews.size(); i++) if (r.texViews[i]) slotOf.emplace(r.texViews[i], uint32_t(i));
    bool texAdded{false};
    MatIndex matIdx;
    std::map<std::array<VkImageView, 32>, uint32_t> sets;   // texture set -> its 32 remap entries (offset in this half's)
    uint32_t* remap{static_cast<uint32_t*>(r.remapBuf.p) + r.roadRemapBase + uint32_t(H) * kRoadRemapSets * 32};
    Job* jobs{static_cast<Job*>(r.roadJobs.p)};
    r.roadBuildKeys.clear();
    const uint32_t base{r.stat.roadBase + uint32_t(H) * r.stat.roadHalf};
    uint32_t used{0}, n{0};
    {
        std::lock_guard lk{c.mu};
        // out of range (where the game drew it), its geometry gone, or in the live scene now: out of the pool
        const size_t n0{r.road.size()};
        std::erase_if(r.road, [&](const RoadPiece& rp) {
            const float ex{r.eye[0] - rp.c.seenEye[0]}, ey{r.eye[1] - rp.c.seenEye[1]};
            bool keep{ex * ex + ey * ey <= rr && !r.carryKeys.count(rp.c.key)};
            for (int k = 0; k < 5 && keep; k++) {
                if (!rp.c.bufs[k]) continue;
                const auto bi{c.buffers.find(rp.c.bufs[k])};
                keep = bi != c.buffers.end() && bi->second.addr == rp.c.addrs[k] && bi->second.size == rp.c.sizes[k];
            }
            if (!keep) r.roadKeys.erase(rp.c.key);
            return !keep;
        });
        r.roadDropped += uint32_t(n0 - r.road.size());
        for (uint32_t i = 0; i < r.road.size(); i++) {
            const RoadPiece& rp{r.road[i]};
            if (int32_t(rp.tag - r.roadTagDone) > 0) { waiting = true; continue; }   // (its inputs not copied yet)
            float d2{0};
            if (rp.hasPos) {   // (its nearest sample point)
                d2 = FLT_MAX;
                for (const auto& q : rp.pos) { const float ex{r.eye[0] - q[0]}, ey{r.eye[1] - q[1]}; d2 = std::min(d2, ex * ex + ey * ey); }
            } else { const float ex{r.eye[0] - rp.c.seenEye[0]}, ey{r.eye[1] - rp.c.seenEye[1]}; d2 = ex * ex + ey * ey; }
            cand.push_back({ d2, i });
        }
        std::sort(cand.begin(), cand.end());
        auto slot = [&](RoadPiece& rp, uint32_t e) -> uint32_t {
            VkImageView& v{rp.c.tex[e]};
            if (v && !c.views.count(v)) v = relinkView(c, rp.c.texSrc[e], rp.c.texFmt[e], &matIdx);   // (the game destroyed it: its set's view now)
            if (!v) return 0;
            if (auto it{slotOf.find(v)}; it != slotOf.end()) return it->second;
            if (r.texViews.size() >= kCookieSlot - 4) { r.roadNoTex++; return 0; }
            r.texViews.push_back(v);
            r.texSrcs.resize(r.texViews.size() - 1); r.texFmts.resize(r.texViews.size() - 1, VK_FORMAT_UNDEFINED); r.texImgs.resize(r.texViews.size() - 1);
            r.texSrcs.push_back(rp.c.texSrc[e]); r.texFmts.push_back(rp.c.texFmt[e]);
            { const auto vi{c.views.find(v)}; r.texImgs.push_back(vi != c.views.end() ? vi->second.image : VK_NULL_HANDLE); }
            slotOf.emplace(v, uint32_t(r.texViews.size() - 1));
            texAdded = true;
            return uint32_t(r.texViews.size() - 1);
        };
        for (const auto& [dd, i] : cand) {
            RoadPiece& rp{r.road[i]};
            if (used + rp.tris > r.stat.roadHalf || n >= kRoadPieces) continue;
            uint64_t pa{0};
            for (const RoadPool& q : r.roadPools) if (q.gen == rp.gen && q.buf.b) pa = bufAddress(h, q.buf);
            if (!pa) continue;
            auto si{sets.find(rp.c.tex)};
            if (si == sets.end()) {
                if (sets.size() >= kRoadRemapSets) continue;
                si = sets.emplace(rp.c.tex, uint32_t(sets.size()) * 32).first;
                for (uint32_t e = 0; e < 32; e++) remap[si->second + e] = slot(rp, e);
            }
            Job j{rp.c.job};
            j.objAddr = pa + rp.c.objOff; j.primAddr = pa + rp.c.primOff; j.matAddr = pa + rp.c.matOff;
            j.pad2 &= kJobMatBits;   // (absolute addresses: the decode reads the material's version and layers from these bits)
            j.pad3 = base + used;  // (fixed slots: this piece's triangles from here)
            j.texBase = r.roadRemapBase + uint32_t(H) * kRoadRemapSets * 32 + si->second;
            j.drawIndexOffset = rp.c.order;
            jobs[n++] = j;
            r.roadBuildKeys.push_back(rp.c.key);
            used += rp.tris;
        }
    }
    r.roadDirty = waiting;
    if (n == 0) { leaveTlas(); return; }
    if (!r.roadBlas[H].as && !createAs(h, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, triGeometry(h, r.stat.tris, kRoadHalfMax, base), kRoadHalfMax,
            kRoadBlasFlags, r.roadBlas[H], r.roadScratch)) {
        h->log("reflections: road layer: no memory for its BLAS (off)");
        freeAs(h, r.roadBlas[H]);
        d.DestroyFence(d.device, r.rfence, nullptr); r.rfence = VK_NULL_HANDLE;
        leaveTlas();
        return;
    }
    if (texAdded) r.texVersion++;   // (its new textures in every slot's array before the half goes into a TLAS)
    writeDecodeSet(h, r.roadDecodeSet, r.roadJobs, r.roadPages, r.roadCounter, r.stat.tris, r.stat.recs, r.heightViews);
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.BeginCommandBuffer(r.rcb, &bi);
    const bool timed{r.rqp && r.ts && r.qreset};
    if (timed) { r.qreset(r.rcb, r.rqp, 0, 3); r.ts(r.rcb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, r.rqp, 0); }
    r.fill(r.rcb, r.roadCounter.b, 0, VK_WHOLE_SIZE, 0);
    barrier(h, r.rcb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    d.CmdBindPipeline(r.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
    d.CmdBindDescriptorSets(r.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &r.roadDecodeSet, 0, nullptr);
    for (uint32_t b0 = 0; b0 < n; b0 += 65535) {   // (pass 3, everything at once like the dynamic decode: fixed slots, no radius)
        uint32_t pc[16]{ 3, r.stat.cap, 4096u, 1u };
        pc[11] = b0;
        d.CmdPushConstants(r.rcb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc);
        d.CmdDispatch(r.rcb, std::min(65535u, n - b0), 1, 1);
    }
    barrier(h, r.rcb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    if (timed) r.ts(r.rcb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.rqp, 1);
    if (r.roadPos.b && n) {   // (each piece's first, middle and last triangle's first point, for where it is: read at the fence)
        std::vector<VkBufferCopy> pc3;
        pc3.reserve(size_t(n) * 3);
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t b0{jobs[k].pad3}, t{jobs[k].indexCount / 3 * std::clamp(jobs[k].instanceCount, 1u, 4096u)};
            const uint32_t at[3]{ b0, b0 + t / 2, b0 + (t ? t - 1 : 0) };
            for (uint32_t q = 0; q < 3; q++) pc3.push_back({ VkDeviceSize(at[q]) * 48, VkDeviceSize(k * 3 + q) * 16, 16 });
        }
        barrier(h, r.rcb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        r.copy(r.rcb, r.stat.tris.b, r.roadPos.b, uint32_t(pc3.size()), pc3.data());
    }
    recordBuild(h, r.rcb, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, triGeometry(h, r.stat.tris, used, base), used,
        kRoadBlasFlags, r.roadBlas[H], r.roadScratch);
    if (timed) r.ts(r.rcb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.rqp, 2);
    d.EndCommandBuffer(r.rcb);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.rcb, 0, nullptr };
    { std::lock_guard l{d.submitMutex}; d.QueueSubmit(d.computeQueue, 1, &si, r.rfence); }
    r.roadBuilding = H; r.roadBuildGen = r.statGen; r.roadBuildTris = used; r.roadBuildPieces = n;
    r.roadLastBuild = r.frameNo; r.roadBuilds++;
}

// a new static scene swapped in (staticStep): the road layer's halves are in its buffers now (none built yet), and the pieces it
// holds leave the pool: every one up to the generation its plan carried (it took all it could), and any it drew itself. The
// rest take the new scene's numbering of the road order (the plan renumbered by rank)
void roadSwap(Host* h) {
    (void)h;
    r.statGen++;
    r.carryKeys.clear();
    for (const Carry& cr : r.carry) r.carryKeys.insert(cr.key);
    leaveTlas();
    const std::vector<double>& vals{r.snapOrderVals};
    std::erase_if(r.road, [&](const RoadPiece& rp) { return (r.roadPlanned && rp.gen <= r.roadPlanGen) || r.carryKeys.count(rp.c.key); });
    {   // the pieces between the same two ranks keep their order among themselves, spread evenly in the room between (rank k:
        // (k + 1) x kOrderStep; each piece's offset from the rank below clamped to the room, several came out on one value: ties)
        std::map<size_t, std::vector<std::pair<uint32_t, size_t>>> between;   // rank below -> (old order, piece)
        for (size_t i = 0; i < r.road.size(); i++) {
            const uint32_t v{r.road[i].c.order};
            const size_t pos{size_t(std::lower_bound(vals.begin(), vals.end(), double(v)) - vals.begin())};
            if (pos < vals.size() && vals[pos] == double(v)) r.road[i].c.order = uint32_t(pos + 1) * kOrderStep;
            else between[pos].push_back({ v, i });
        }
        for (auto& [pos, list] : between) {
            std::sort(list.begin(), list.end());
            const size_t n{list.size()};
            for (size_t k = 0; k < n; k++)
                r.road[list[k].second].c.order = uint32_t(pos) * kOrderStep + uint32_t(std::clamp<size_t>((k + 1) * kOrderStep / (n + 1), 1, kOrderStep - 1));
        }
    }
    r.roadKeys.clear();
    for (const RoadPiece& rp : r.road) r.roadKeys.insert(rp.c.key);
    if (r.roadPlanned) {
        for (RoadPool& pl : r.roadPools) if (pl.gen <= r.roadPlanGen) retirePool(pl);
        std::erase_if(r.roadPools, [](const RoadPool& pl) { return !pl.buf.b; });
        r.roadPlanned = false;
    }
    r.roadDirty = !r.road.empty();
    r.roadLastBuild = 0;
}

// another level (planSnapshot), or the road layer's pool given up: every piece and pool buffer
void roadClear(Host* h) {
    (void)h;
    r.road.clear(); r.roadKeys.clear(); r.roadPend.clear();
    for (RoadPool& pl : r.roadPools) retirePool(pl);
    r.roadPools.clear();
    r.roadPlanned = false;
    leaveTlas();
}

void roadFree(Host* h) {
    DeviceData& d{*h->d};
    for (As& a : r.roadBlas) freeAs(h, a);
    for (RoadPool& pl : r.roadPools) freeBuf(h, pl.buf);
    r.roadPools.clear();
    for (Buf* b : { &r.roadScratch, &r.roadJobs, &r.roadCounter, &r.roadPages, &r.roadFlag, &r.roadPos }) freeBuf(h, *b);
    if (r.rfence) d.DestroyFence(d.device, r.rfence, nullptr);
    r.rfence = VK_NULL_HANDLE;
}

// the TLAS's last instance (writeSlotConstants): the live half, static to the kernels (binding-table offset 0), its triangles'
// records at its first triangle in the static scene's (custom index)
bool roadInstance(Host* h, VkAccelerationStructureInstanceKHR& in) {
    if (!g.roadLayer || r.roadLive < 0 || !r.roadLiveTris || !r.roadBlas[r.roadLive].as || !r.stat.roadHalf) return false;
    in.mask = 0xFF;
    in.instanceCustomIndex = r.stat.roadBase + uint32_t(r.roadLive) * r.stat.roadHalf;
    in.instanceShaderBindingTableRecordOffset = 0;
    in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR | VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
    in.accelerationStructureReference = asAddress(h, r.roadBlas[r.roadLive]);
    return true;
}

}   // namespace z12rays::rtmod
