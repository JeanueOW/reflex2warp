#pragma once
// HLSL for the add-on's own small passes, compiled at start-up with d3dcompiler_47.dll (shader model 5.1,
// root signatures declared in the shaders).

namespace r2w::shaders {

#define R2W_CS_RS                                                                                          \
    "#define RS \"RootConstants(num32BitConstants=32, b0), DescriptorTable(SRV(t0, numDescriptors=4)), " \
    "DescriptorTable(UAV(u0, numDescriptors=4))\"\n"

#define R2W_FG_RS                                                                                          \
    "#define RS \"RootConstants(num32BitConstants=32, b0), DescriptorTable(SRV(t0, numDescriptors=4)), " \
    "DescriptorTable(UAV(u0, numDescriptors=12))\"\n"

// Calibrate the layer while the input backbuffer and HUD-less scene still
// refer to the same pose. A later interpolated picture cannot be that pair.
//
// Some HUD parts belong to something in the world (an objective, an item to pick up): the game draws them where its
// camera sees that thing. They already sit right in every picture and have to turn with the scene, so they stay in it.
// Only what holds its place on the screen while the camera turns goes into the layer. The passes: main, field (compares
// the HUD with the frame before's), gather and settle (large things), spread (several times) and mend.
constexpr const char* kFgHud = R2W_FG_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; uint separate_alpha; uint paired;
    uint track;     // tell the signs in the world from the rest
    uint known;     // the frame before's HUD is there and to_prior leads to it
    float distant;  // the depth of the far plane
    uint turn;      // spread: which way round; gather, settle: what they are for (see there)
    row_major float4x4 to_prior;  // this frame's clip space -> the frame before's
    uint recover;   // the pair shows what the tag leaves out (SDR)
};
Texture2D<float4> scene : register(t0);
Texture2D<float4> ui : register(t1);
Texture2D<float4> finished : register(t2);
RWTexture2D<float4> background : register(u0);
RWTexture2D<float4> layer_out : register(u1);
RWTexture2D<float4> repaired : register(u2);  // the same UI for DLSS-G itself, in the format of the game's tag
RWByteAddressBuffer steps : register(u3);     // 32 px tiles, two sides: sums of the step in rgb, count. Then untagged UI
RWTexture2D<uint> hud_now : register(u4);     // a quarter of the size: opacity, brightness (16 bits each)
RWTexture2D<uint> hud_before : register(u5);  // (mend clears it for the next frame)
// 8 px cells. -1: holds its place on the screen, 1: moves with the world. `world` is kept for the next frame.
RWTexture2D<float> world : register(u6);
RWTexture2D<float> world_next : register(u7);
RWTexture2D<uint> evidence : register(u8);    // half floats: evidence * weight, weight (0: no HUD here)
// What hangs together. For each cell, 28 bytes: the first cell of its thing (kNone: no HUD), 1 if the game's tag leaves it
// out, and how much closer the HUD is to having moved with the world (kDecided: settled, 1 or -1 times that). Then, in the
// first cell, sums over the thing: its cells (and kTouches: some lie against a settled thing), what speaks for the screen,
// what speaks for the world (1/64), and the frame before's answers (1/64).
globallycoherent RWByteAddressBuffer things : register(u9);
static const uint kNone = 0xffffffff, kTouches = 0x80000000;
static const float kDecided = 1000;
groupshared uint sums[36];
groupshared uint covered;  // which of the group's four cells show HUD, then where the game tagged it
groupshared uint untagged;  // how many of the group's pixels show UI that the tag leaves out
static const int2 kSides[4] = {int2(0, -1), int2(-1, 0), int2(0, 1), int2(1, 0)};

float tagged(int2 at)
{
    const float4 tag = ui.Load(int3(at, 0));
    return saturate(separate_alpha ? tag.r : tag.a);
}
float opacity(int2 at, out bool missed, out float tag)
{
    const int3 p = int3(at, 0);
    tag = tagged(at);
    float a = tag;
    // UI drawn into a 10-bit picture leaves only two bits of alpha: a glow, a soft edge or thin glass is tagged as
    // scene (Atomic Heart). The pair still shows it. Take the smallest opacity that can explain the difference,
    // beyond a rounding step of the picture.
    missed = false;
    [branch] if (recover && a < 1) {
        const float3 h = scene.Load(p).rgb;
        const float3 d = finished.Load(p).rgb - h;
        const float3 sure = max(abs(d) - 1.5 / 1023, 0);
        const float3 least = sure / max(d < 0 ? h : 1 - h, 1e-5);
        const float need = saturate(max(least.r, max(least.g, least.b)));
        // (Fainter than that does not show. An effect over much of the picture is no UI either: see mend.)
        if (need > a + 0.01 && max(abs(d.r), max(abs(d.g), abs(d.b))) > 0.008) {
            missed = true;
            a = need;
        }
    }
    return a;
}
float opacity(int2 at) { bool missed; float tag; return opacity(at, missed, tag); }
bool inside(int2 at) { return all(at >= 0) && all(at < int2(size)); }
// After the tiles of `steps`: how many pixels show UI that the tag leaves out.
uint untagged_at() { return 32 * ((size.x + 31) / 32) * ((size.y + 31) / 32); }

void split(uint2 id)
{
    const int2 at = id;
    const float3 h = scene.Load(int3(at, 0)).rgb;
    background[at] = scene.Load(int3(at, 0));
    bool missed;
    float tag;
    const float a = opacity(at, missed, tag);
    const bool left_out = missed && tag <= 0.01;
    if (left_out) InterlockedAdd(untagged, 1);
    float3 ink = 0;
    [branch] if (paired && a > 0) {
        // A UI texture can have valid coverage but RGB from a different
        // colour space or processing stage. Measure the contribution in the
        // backbuffer's encoding. Never subtract the tag's RGB from a picture.
        ink = clamp(finished.Load(int3(at, 0)).rgb - (1 - a) * h, 0, a);
    }
    // Premultiplied ink never exceeds its opacity. Inverted, it tells ps_compose that DLSS-G did not know this UI.
    layer_out[at] = float4(left_out && a < 0.48 ? 1 - ink : ink, a);
    if (paired) repaired[at] = separate_alpha ? a.xxxx : float4(ink, a);
    [branch] if (track && a > 0) {
        InterlockedOr(covered, (tag > 0.15 ? 17 : 1) << ((id.y & 8) / 4 + (id.x & 8) / 8));
        // Shared by the four nearest, or a thin line could move by a few pixels and leave no trace.
        const float2 part = (float2(id % 16) + 2.5) / 4;
        const uint2 whole = uint2(part);
        const float2 f = part - whole;
        const float bright = dot(ink, float3(0.3, 0.6, 0.1));
        [unroll] for (uint k = 0; k < 4; ++k) {
            const uint2 c = uint2(k & 1, k >> 1);
            const float share = (c.x ? f.x : 1 - f.x) * (c.y ? f.y : 1 - f.y) * 3750;  // 60000 for all 16
            InterlockedAdd(sums[(whole.y + c.y) * 6 + whole.x + c.x], uint(a * share + 0.5) | uint(bright * share + 0.5) << 16);
        }
    }

    // The HUD-less picture can contain a faint copy of the HUD itself, hidden under its solid parts (Atomic Heart's
    // health bar), until the warp moves it out from behind them. Measure the step in the scene across their outline.
    [branch] if (paired && a >= 0.9) {
        [loop] for (int k = 0; k < 4; ++k) {
            const int2 d = kSides[k];
            const int2 far = at + 3 * d, deep = at - 4 * d;
            [branch] if (inside(far) && inside(deep) && opacity(at + d) < 0.9) {
                [branch] if (opacity(far) < 0.02 && opacity(deep) >= 0.9) {
                    const int3 step = int3(round((scene.Load(int3(deep, 0)).rgb - scene.Load(int3(far, 0)).rgb) * 1023));
                    const uint tile = 32 * (id.y / 32 * ((size.x + 31) / 32) + id.x / 32) + (k < 2 ? 0 : 16);
                    steps.InterlockedAdd(tile, uint(step.r));
                    steps.InterlockedAdd(tile + 4, uint(step.g));
                    steps.InterlockedAdd(tile + 8, uint(step.b));
                    steps.InterlockedAdd(tile + 12, 1);
                }
            }
        }
    }
}

uint2 cells() { return (size + 15) / 16 * 2; }
uint place(uint2 cell) { return 28 * (cell.y * cells().x + cell.x); }

[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    if (index < 36) sums[index] = 0;
    if (index == 0) {
        covered = 0;
        untagged = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < size)) split(id.xy);
    GroupMemoryBarrierWithGroupSync();
    if (index == 0 && untagged) steps.InterlockedAdd(untagged_at(), untagged);
    [branch] if (track && index < 36 && sums[index]) {
        const int2 at = int2(group.xy * 4) + int2(index % 6, index / 6) - 1;
        if (all(at >= 0)) InterlockedAdd(hud_now[at], sums[index]);
    }
    [branch] if (track && index < 4) {
        const uint own = place(group.xy * 2 + uint2(index & 1, index >> 1));
        things.Store4(own, uint4(covered >> index & 1 ? own : kNone, covered >> index & 16 ? 0 : 1, 0, 0));
        things.Store3(own + 16, uint3(0, 0, 0));
    }
}

float2 unpack(uint v) { return float2(v & 0xffff, v >> 16) / 60000; }

// The first cell of the thing that a cell belongs to, as far as it is known.
uint first_of(uint own)
{
    uint next = things.Load(own);
    [allow_uav_condition] for (uint k = cells().x * cells().y; k && next != own; --k) {
        const uint after = things.Load(next);
        if (after != next) things.InterlockedMin(own, after);  // a shorter way for the others
        own = next;
        next = after;
    }
    return own;
}
void join(uint a, uint b)
{
    [allow_uav_condition] for (int k = 0; k < 64; ++k) {
        a = first_of(a);
        b = first_of(b);
        if (a == b) return;
        const uint low = min(a, b), high = max(a, b);
        uint was;
        things.InterlockedMin(high, low, was);
        if (was == high) return;
        a = low;  // another cell was faster: join what it chose as well
        b = was;
    }
}

// How far the HUD around a cell is from the frame before's, moved by `shift` quarter pixels. Each takes half of what is
// left of a whole step, so that both are blurred alike in between.
float mismatch(int2 corner, float2 shift)
{
    const int2 whole = int2(round(shift));
    const float2 f = 0.5 * (shift - whole), w = abs(f);
    const int2 d = f < 0 ? -1 : 1;
    float apart = 0;
    [loop] for (int y = 0; y < 6; ++y) [loop] for (int x = 0; x < 6; ++x) {
        const int2 p = corner + int2(x, y), q = p + whole;
        float2 a = unpack(hud_now[p]), b = unpack(hud_before[q]);
        [branch] if (any(w > 0.01)) {
            a = lerp(lerp(a, unpack(hud_now[p - int2(d.x, 0)]), w.x),
                     lerp(unpack(hud_now[p - int2(0, d.y)]), unpack(hud_now[p - d]), w.x), w.y);
            b = lerp(lerp(b, unpack(hud_before[q + int2(d.x, 0)]), w.x),
                     lerp(unpack(hud_before[q + int2(0, d.y)]), unpack(hud_before[q + d]), w.x), w.y);
        }
        apart += dot(abs(a - b), 1);
    }
    return apart;
}

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void field(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= cells())) return;
    const int2 cell = id.xy, corner = cell * 2 - 2;
    float prior = world[cell];
    if (!((hud_now[cell * 2] | hud_now[cell * 2 + int2(1, 0)] | hud_now[cell * 2 + int2(0, 1)] | hud_now[cell * 2 + 1]) & 0xffff)) {
        // Nothing here now. A part of the fixed HUD can come back.
        evidence[cell] = 0;
        world_next[cell] = clamp(prior, -0.3, 0);
        return;
    }
    float found = 0, weight = 0;
    [branch] if (known) {
        // (positions in quarter pixels)
        const float2 whole = float2(size) / 4, centre = float2(cell * 2 + 1);
        const float4 from = mul(float4(centre / whole * float2(2, -2) + float2(-1, 1), distant, 1), to_prior);
        [branch] if (from.w > 1e-6) {
            const float2 far_away = (from.xy / from.w * float2(0.5, -0.5) + 0.5) * whole - centre;
            // Something nearer lies further along this line, once the camera itself moved.
            const float4 nearer = distant > 0.5 ? -to_prior[2] : to_prior[2];
            const float2 way = (nearer.xy - from.xy / from.w * nearer.w) * float2(0.5, -0.5) * whole;
            const float reach = length(way) / max(from.w + nearer.w, 1e-3);
            const int steps_there = reach > 0.1 ? 20 : 0;
            const float still = mismatch(corner, 0);
            float moved = mismatch(corner, far_away);
            float2 shift = far_away;
            [loop] for (int k = 1; k <= steps_there; ++k) {
                const float2 at = far_away + normalize(way) * min(0.4 * k, reach);
                const float m = mismatch(corner, at);
                if (m < moved) { moved = m; shift = at; }
            }
            // The inside of a plain sign looks the same either way. Its outline decides for it (spread).
            const float e = still - moved;
            if (abs(e) > 0.1 + 0.3 * (still + moved)) {
                weight = min(4 * abs(e), 16);
                found = weight * sign(e);
                things.Store(place(cell) + 8, asuint(e));
            }
            prior = 0.5 * (prior + world[int2(floor((centre + shift) / 2))]);
            // Something that was in neither place is new. What was fixed here before says nothing about it.
            float ink = 0;
            [loop] for (int y = 0; y < 6; ++y) [loop] for (int x = 0; x < 6; ++x)
                ink += dot(unpack(hud_now[corner + int2(x, y)]) + unpack(hud_before[corner + int2(x, y)]), 1);
            if (min(still, moved) > 0.7 * ink) prior = 1;
        }
    }
    // Without any evidence yet it stays in the scene.
    found += 0.5 * prior + 0.02;
    weight += 0.5 * abs(prior) + 0.02;
    evidence[cell] = f32tof16(found) | f32tof16(weight) << 16;
    world_next[cell] = found / weight;
    const uint2 own = things.Load2(place(cell));
    [branch] if (own.x != kNone) {
        [unroll] for (int k = 0; k < 4; ++k) {
            const int2 beside = cell + int2(k < 3 ? k - 1 : -1, k < 3 ? -1 : 0);
            [branch] if (all(beside >= 0) && beside.x < int(cells().x)) {
                const uint2 there = things.Load2(place(beside));
                [branch] if (there.x != kNone && there.y == own.y) join(place(cell), place(beside));
            }
        }
    }
}

// A popup is one thing, although its cells do not agree: scenery shines through its glass, and its liquid edges bend what
// is behind them (Atomic Heart). Judged on their own they would tear it apart, part of it sliding with the scene. Whatever
// is far larger than any sign in the world follows all of its cells together. Smaller things touch without belonging
// together, a ring and the crosshair: those stay with spread.
// First what the game tagged (turn 0). Then what its tag leaves out (1): fainter glass, a popup that fades, a veil over the
// picture. The tagged HUD it lies against has a say in that. Last the smaller tagged things on it (2), a line of letters
// or a loot ring, each on its own evidence.
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void gather(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= cells())) return;
    const uint own = place(id.xy);
    const uint3 cell = things.Load3(own);
    if (cell.x == kNone || cell.y != (turn & 1)) return;
    const uint first = first_of(own);
    things.Store(own, first);
    float e = asfloat(cell.z);
    float2 votes = max(float2(-e, e), 0);  // for the screen, for the world
    [branch] if (turn) {
        bool touches = false;
        [unroll] for (int k = 0; k < 4; ++k) {
            const int2 beside = int2(id.xy) + kSides[k];
            const uint3 there = all(beside >= 0) && all(beside < int2(cells())) ? things.Load3(place(beside)) : kNone;
            if (there.x == kNone || there.y == cell.y) continue;
            e = asfloat(there.z);
            votes += clamp(float2(-e, e), 0, 72);  // (no cell of its own can say more)
            touches = touches || abs(e) == kDecided;
        }
        if (touches) things.InterlockedOr(first + 12, kTouches);
        if (turn == 2) return;  // (its sums are there already)
    }
    things.InterlockedAdd(first + 12, 1);
    things.InterlockedAdd(first + 16, uint(votes.x * 64));
    things.InterlockedAdd(first + 20, uint(votes.y * 64));
    things.InterlockedAdd(first + 24, asuint(int(round(world[id.xy] * 64))));
}
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void settle(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= cells())) return;
    const uint own = place(id.xy);
    const uint2 cell = things.Load2(own);
    if (cell.x == kNone || cell.y != (turn & 1)) return;
    const uint4 thing = things.Load4(cell.x + 12);
    const bool large = (thing.x & ~kTouches) >= max(200, cells().x * cells().y / 200), touches = thing.x & kTouches;
    const float votes = float(thing.z) - float(thing.y);
    // A small thing on top is settled once there is something to tell by, as one, but by itself: what it was before and
    // what it lies on say nothing about it.
    if (turn == 2 ? large || !touches || votes == 0 : !large && !touches) return;
    // A large one stays what it was until enough speaks against that. A new one holds its place.
    const float answer = votes + (turn == 2 ? 0 : 0.5 * float(asint(thing.w))) > 0 ? 1 : -1;
    things.Store(own + 8, asuint(kDecided * answer));
    world_next[id.xy] = answer;
    // Without evidence spread leaves it alone, and it has no part in what its neighbours become.
    evidence[id.xy] = turn == 1 ? 0 : f32tof16(kDecided * answer) | f32tof16(kDecided) << 16;
}

// Parts that touch share their evidence, the nearest counts most.
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void spread(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= cells())) return;
    const int2 at = id.xy;
    const uint own = evidence[at];
    float value;
    [branch] if (!own) {
        value = turn ? world[at] : world_next[at];
    } else {
        float sum = f16tof32(own), weight = f16tof32(own >> 16);
        [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 p = at + int2(x, y);
            if ((x || y) && all(p >= 0) && evidence[p]) {
                sum += turn ? world[p] : world_next[p];
                weight += 1;
            }
        }
        value = clamp(sum / weight, -1, 1);
    }
    if (turn) world_next[at] = value;
    else world[at] = value;
}

// What the scene keeps. DLSS-G gets it as the game tagged it.
void leave(int2 at)
{
    layer_out[at] = 0;
    const float4 tag = ui.Load(int3(at, 0));
    if (paired) repaired[at] = separate_alpha ? tag.rrrr : tag;
}

// Leaves the signs in the world to the scene, and what the tag leaves out once it covers a quarter of the picture: an
// effect over the picture, no UI. Takes a copy of the HUD out of the HUD-less picture. It shows as the same step on
// opposite sides: the scenery's own slope has opposite signs there.
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void mend(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    if (track && index < 16) hud_before[group.xy * 4 + uint2(index % 4, index / 4)] = 0;
    if (any(id.xy >= size)) return;
    const int2 at = id.xy;
    [branch] if (track && world[at / 8] > 0) {
        leave(at);  // DLSS-G moves these well by itself
        return;
    }
    [branch] if (!paired) return;
    bool missed;
    float tag;
    const float opaque = opacity(at, missed, tag);
    [branch] if (missed && tag <= 0.01 && steps.Load(untagged_at()) * 4 > size.x * size.y) {
        leave(at);
        return;
    }
    if (opaque < 0.8) return;
    const int2 tiles = int2(size + 31) / 32, own = at / 32;
    int4 sum[2] = {int4(0, 0, 0, 0), int4(0, 0, 0, 0)};
    [loop] for (int y = max(own.y - 1, 0); y <= min(own.y + 1, tiles.y - 1); ++y)
        [loop] for (int x = max(own.x - 1, 0); x <= min(own.x + 1, tiles.x - 1); ++x) {
            const uint tile = 32 * (y * tiles.x + x);
            sum[0] += int4(steps.Load4(tile));
            sum[1] += int4(steps.Load4(tile + 16));
        }
    if (min(sum[0].w, sum[1].w) < 16) return;
    const float3 a = float3(sum[0].rgb) / (1023.0 * sum[0].w), b = float3(sum[1].rgb) / (1023.0 * sum[1].w);
    const float3 step = a * b > 0 ? 2 * a * b / (a + b) : 0;  // the slope cancels out, and one side alone is no proof
    if (max(abs(step.r), max(abs(step.g), abs(step.b))) < 0.008) return;
    // The copy can be a little narrower than what hides it. Stay within the colours around.
    float3 low = 1, high = 0;
    [loop] for (int k = 0; k < 4; ++k)
        [loop] for (int i = 1; i <= 24; ++i) {
            const int2 out_there = at + 2 * i * kSides[k];
            if (!inside(out_there)) break;
            if (opacity(out_there) < 0.02) {
                [unroll] for (int j = 2; j <= 8; j += 2) {
                    if (!inside(out_there + j * kSides[k])) break;
                    const float3 c = scene.Load(int3(out_there + j * kSides[k], 0)).rgb;
                    low = min(low, c);
                    high = max(high, c);
                }
                break;
            }
        }
    const float4 h = scene.Load(int3(at, 0));
    float3 clean = h.rgb - step;
    if (all(low <= high)) clean = clamp(clean, low, high);
    background[at] = float4(saturate(clean), h.a);
}
)hlsl";

// The game's depth (any depth format DLSS accepts) -> R32_FLOAT, recorded right after DLSS. Copies the
// DLSS depth subrect (base, size) to the top-left corner of the copy.
constexpr const char* kDepthCopy = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; uint2 base;
    uint2 mv_size; uint2 mv_base;
    float2 mv_scale;
    uint grid, every;  // which of the two copies of the vectors are wanted
};
Texture2D<float> src : register(t0);
Texture2D<float2> motion : register(t1);
RWTexture2D<float> dst : register(u0);
RWByteAddressBuffer samples : register(u1);
RWTexture2D<float2> vectors : register(u2);  // current to previous, in UVs, for each pixel of dst
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = src.Load(int3(id.xy + base, 0));
    [branch] if (every) vectors[id.xy] = motion.Load(int3(mv_base + uint2((id.xy + 0.5) / size * mv_size), 0)) * mv_scale;
    // Consume the borrowed DLSS vectors on this list while the game still owns
    // the inputs. A sparse grid of current-to-previous UVs is enough for the camera.
    [branch] if (grid && id.x < 16 && id.y < 10) {
        float2 uv = (id.xy + 0.5) / float2(16, 10);
        float2 delta = motion.Load(int3(mv_base + uint2(uv * mv_size), 0)) * mv_scale;
        float depth = src.Load(int3(base + uint2(uv * size), 0));
        samples.Store3(12 * (id.y * 16 + id.x), asuint(float3(delta, depth)));
    }
}
)hlsl";

// The game's depth (Streamline tag or DLSS copy, any resolution) -> the warp's depth texture: the depth
// the warp's own projection (near_o, far_o, standard Z) gives each pixel's view distance. The game's
// depth value d is at distance w = |lin_b / (d - lin_a)|. Nearest sample of the source area
// (base, extent) for every output pixel.
constexpr const char* kDepthConvert = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; uint2 extent; float lin_a; float lin_b; float near_o; float far_o; uint probe; uint shoulders; };
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
RWByteAddressBuffer stats : register(u1);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(size);
    const int2 p = int2(base) + min(int2(uv * float2(extent)), int2(extent) - 1);
    const float d = src.Load(int3(p, 0));
    float w = abs(lin_b / (d - lin_a));
    w = (w < far_o) ? max(w, near_o) : far_o;  // the far plane, infinity and NaN: far
    dst[id.xy] = far_o / (far_o - near_o) * (1.0 - near_o / w);
    // Concentrate samples around the centre where a narrow subject can pass between columns.
    // The first word belongs to HUD coverage.
    // Without a camera transform an over-the-shoulder character can fall
    // entirely between the central probes. Cover both sides at 2.5% intervals.
    uint columns = shoulders ? 25 : 13;
    [branch] if (probe && id.x < columns && id.y < 9) {
        const float xs[13] = {0.085, 0.18, 0.34, 0.41, 0.455, 0.478, 0.50, 0.522, 0.545, 0.59, 0.66, 0.82, 0.915};
        float x = xs[min(id.x,12u)];
        if (shoulders) {
            float t = abs(float(id.x) - 12);
            x = t >= 12 ? 0.085 : t >= 11 ? 0.18 : 0.5 - t * 0.025;
            if (id.x > 12) x = 1 - x;
        }
        float2 at = float2(x, 0.44 + 0.04 * id.y);
        int2 k = int2(base) + min(int2(at * extent), int2(extent) - 1);
        float z = abs(lin_b / (src.Load(int3(k, 0)) - lin_a));
        stats.Store(4 * (1 + id.y * columns + id.x), asuint(z > near_o && z < far_o ? z : far_o));
    }
}
)hlsl";

// Fills a texture with one value (the warp's depth when the game's cannot be used: the far plane).
constexpr const char* kFill = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float value; uint unused; };
RWTexture2D<float> dst : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = value;
}
)hlsl";

// HUD coverage. Keep the binary area test for menus even when the UI is translucent.
constexpr const char* kCoverage = R2W_CS_RS R"hlsl(
// 0: regular UI, 1: FG difference, 2/3: Streamline RGBA or alpha, 4: paired SDR,
// 5: DLSS-G layer, 6/7: Streamline RGBA or alpha on a rendered picture, 8: legacy DLSS-G.
cbuffer Params : register(b0) { uint2 size; float threshold; uint radius; uint mode; uint3 unused; };
Texture2D<float4> frame : register(t0);
Texture2D<float4> hudless : register(t1);
Texture2D<float4> tagged_ui : register(t2);
RWTexture2D<float4> ui : register(u0);
RWByteAddressBuffer stats : register(u1);
RWTexture2D<float4> coverage : register(u2);
groupshared uint g_count;
// Given only before/after colours, alpha is ambiguous. Recover the smallest
// opacity that keeps the foreground in gamut. For dark shadows and white
// glyphs fit a common attenuation to avoid dividing by a nearly black channel.
float4 paired_ui(float3 c, float3 h)
{
    float3 d = c - h;
    float3 lower = max(-d / max(h, 1e-5), d / max(1 - h, 1e-5));
    float alpha = saturate(max(lower.x, max(lower.y, lower.z)));
    float dark = saturate(-dot(d, h) / max(dot(h, h), 1e-6));
    float light = saturate(dot(d, 1 - h) / max(dot(1 - h, 1 - h), 1e-6));
    if (dark > 0 && all(abs(d + h * dark) < 0.005)) alpha = dark;
    else if (light > 0 && all(abs(d - (1 - h) * light) < 0.005)) alpha = light;
    // A neighbouring letter may admit a weak antialiased edge, but it
    // cannot turn equal scene pixels into opaque copies of the old picture.
    return float4(clamp(d + h * alpha, 0, alpha), alpha);
}
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) g_count = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < size) && (mode == 2 || mode == 3 || mode == 5 || mode == 6 || mode == 7))
    {
        const int3 p = int3(id.xy, 0);
        const float4 v = tagged_ui.Load(p);
        float a = saturate(mode == 3 || mode == 7 ? v.r : v.a);
        // Native coverage already includes antialiasing. The menu counter
        // is binary, but neither dilation nor its threshold belongs in alpha.
        if (mode == 5) coverage[id.xy] = v;
        else if (mode < 4) coverage[id.xy] = a;
        else {
            // Matched before/after pair, possibly in a different colour
            // space than the UI tag. Keep the residual in the frame encoding.
            float3 ink = frame.Load(p).rgb - (1 - a) * hudless.Load(p).rgb;
            ui[id.xy] = a > 0 ? float4(ink, a) : 0;
        }
        // Only what the game tagged can be a menu, not the faint UI that the DLSS-G input pass added.
        const bool added = mode == 5 && a < 0.49 && min(v.r, min(v.g, v.b)) > a + 0.01;
        if (a > 0.01 && !added) InterlockedAdd(g_count, 1);
    }
    else if (all(id.xy < size))
    {
        const int r = (int)radius;
        const int2 hi = int2(size) - 1;
        float a = 0;
        [loop] for (int y = -r; y <= r; ++y)
        {
            [loop] for (int x = -r; x <= r; ++x)
            {
                const int2 p = clamp(int2(id.xy) + int2(x, y), int2(0, 0), hi);
                [branch] if (mode == 8) {
                    if (tagged_ui.Load(int3(p, 0)).a > 0.01) a = 1;
                } else {
                    const float3 c = frame.Load(int3(p, 0)).rgb;
                    const float3 h = hudless.Load(int3(p, 0)).rgb;
                    const float3 d = abs(c - h);
                    const float scale = max(1.0, max(h.r, max(h.g, h.b)));  // relative above 1 (scRGB HDR)
                    if (max(d.r, max(d.g, d.b)) > threshold * scale) a = 1;
                }
            }
        }
        if (mode == 0)
            ui[id.xy] = float4(frame.Load(int3(id.xy, 0)).rgb * a, a);
        else if (mode == 4)
            ui[id.xy] = a > 0 ? paired_ui(frame.Load(int3(id.xy, 0)).rgb, hudless.Load(int3(id.xy, 0)).rgb) : 0;
        else
            coverage[id.xy] = a;
        if (a > 0) InterlockedAdd(g_count, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && g_count) stats.InterlockedAdd(0, g_count);
}
)hlsl";

// First-person weapon mask from the game's depth: red = 1 where nearer than the threshold.
constexpr const char* kMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; uint2 extent; float threshold; uint inverted; };
Texture2D<float> depth : register(t0);
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(size);
    const int2 p = int2(base) + min(int2(uv * float2(extent)), int2(extent) - 1);
    const float d = depth.Load(int3(p, 0));
    const bool nearer = inverted ? (d > threshold) : (d < threshold);
    mask[id.xy] = nearer ? 1.0 : 0.0;
}
)hlsl";

// First-person cameras: what is nearer than `limit` (game units) stays where it is (the hands, the weapon), from the
// warp's own depth (its projection: near_o, far_o, standard Z). (After chasmlol's reflex2-framewarp-reshade, MIT.)
// The depth has the render resolution: grown by `radius` pixels, it covers the edges the upscaler drew past it.
// The depth is the rendered frame's. A generated picture shows a swaying weapon on its way there, so its mask comes from
// where kNearSplit found each held pixel to be by then: a sliver left out of the mask would jump with the scenery.
#define R2W_NEAR_SPLIT "#define PROVEN 10\n#define SETTLED 60\n"  // frames

constexpr const char* kNearMask = R2W_CS_RS R2W_NEAR_SPLIT R"hlsl(
cbuffer Params : register(b0) { uint2 size; float near_o; float far_o; float limit; int radius; uint place; uint unused; };
Texture2D<float> depth : register(t0);
Texture2D<float> scenery : register(t1);   // kNearSplit: 1 where something near goes past with the scene
ByteAddressBuffer proof : register(t2);    // and whether that can be believed
Texture2D<uint> paths : register(t3);      // kNearSplit: a bit for each generated picture (`place`) with something held here
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const bool split = int(proof.Load(0)) >= PROVEN;
    float held = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int3 p = int3(clamp(int2(id.xy) + int2(x, y) * radius, int2(0, 0), int2(size) - 1), 0);
            [branch] if (place) {
                if (paths.Load(int3(p.xy >> 1, 0)) & place) held = 1;
            } else {
                const float k = 1.0 - depth.Load(p) * (far_o - near_o) / far_o;
                const float w = k > 1e-6 ? near_o / k : far_o;
                [branch] if (w < limit && !(split && scenery.Load(p) > 0.5)) held = 1;
            }
        }
    mask[id.xy] = held;
}
)hlsl";

// First person: distance alone cannot tell the weapon from a wall right in front of the player. Their motion can. The
// weapon stays where it is on the screen while the camera turns or walks, scenery goes past as its depth demands.
// Runs twice for each game frame. First (`begin`) it counts the votes of the frame before, so that everything after it
// goes by the same score. Then it looks at each pixel: what one was found to be stays until there is new evidence there.
// Also marks where what is held will be in each of the frame's generated pictures: along its motion vector.
constexpr const char* kNearSplit = R2W_CS_RS R2W_NEAR_SPLIT R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; float near_o; float far_o;
    float limit; float lin_a; float lin_b; uint turn;
    row_major float4x4 to_previous;
    uint2 source;  // the size of the vectors
    uint pictures;  // of the frame, with its own (0: none generated)
    uint begin;     // only counts the votes and empties `paths`
};
Texture2D<float> depth : register(t0);
Texture2D<float2> vectors : register(t1);
RWTexture2D<float> scenery : register(u0);
// The score. Then, of this frame and the one before by turns: the votes for held, for scenery and for something that
// moves by itself, and how far the first and the last kind moved (1/16 px, all of them together).
RWByteAddressBuffer proof : register(u1);
RWTexture2D<uint> paths : register(u2);  // half the size
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint now = turn ? 20 : 4, last = turn ? 4 : 20;
    [branch] if (begin) {
        if (all(id.xy < (size + 1) / 2)) paths[id.xy] = 0;
        [branch] if (!any(id.xy)) {
            // A game whose vectors leave the weapon's own motion out would send it off with the scene. Wait until something
            // near was seen to stay with the camera in enough frames, more than there were with scenery alone. A weapon
            // that swings as fast as the view turns is no proof, but not scenery alone either.
            const uint3 votes = proof.Load3(last);
            const uint enough = size.x * size.y / 6400;  // a 400th of the picture: one pixel in 16 votes
            int score = int(proof.Load(0));
            [branch] if (score < SETTLED) {
                // At SETTLED the decision stays until the frame textures are recreated: mixed evidence must not make the picture flicker.
                if (votes.x > enough) score = score + 1 == PROVEN ? 2 * PROVEN : score + 1;
                else if (votes.y > enough && votes.z <= enough) score = score == PROVEN ? 0 : max(score - 1, -20);
                proof.Store(0, uint(score));
            }
            proof.Store4(last, uint4(0, 0, 0, 0));
        }
        return;
    }
    if (any(id.xy >= size)) return;
    const float k = 1.0 - depth.Load(int3(id.xy, 0)) * (far_o - near_o) / far_o;
    const float z = k > 1e-6 ? near_o / k : far_o;
    if (z >= 1.5 * limit) return;
    const float2 uv = (id.xy + 0.5) / size;
    float2 delta = vectors.Load(int3(uv * source, 0));
    const bool known = all(abs(delta) <= 1);
    if (!known) delta = 0;
    const float2 actual = delta * size;
    bool past = scenery[id.xy] > 0.5;
    const float4 from = mul(float4(uv * float2(2, -2) + float2(-1, 1), lin_a + lin_b / z, 1), to_previous);
    [branch] if (known && from.w > 1e-6) {
        const float2 expected = (from.xy / from.w * float2(0.5, -0.5) + 0.5 - uv) * size;
        const float speed = length(expected), off = length(actual - expected);
        const bool goes = speed > 1.5 && off < 0.35 * speed + 0.3;
        const bool stays = off > max(0.6 * speed, 2.0);  // with the camera, or by itself
        if (goes || stays) {
            past = goes;
            scenery[id.xy] = goes ? 1 : 0;
        }
        if (z < limit && !any(id.xy & 3)) {
            if (goes && speed > 4) proof.InterlockedAdd(now + 4, 1);
            else if (stays) {
                proof.InterlockedAdd(now + (speed > 4 && length(actual) < 0.5 * speed ? 0 : 8), 1);
                proof.InterlockedAdd(now + 12, uint(length(actual) * 16));
            }
        }
    }
    // One pixel in four: `paths` has half the size, and the mask grows it.
    const bool proven = int(proof.Load(0)) >= PROVEN;
    [branch] if (pictures > 1 && z < limit && !any(id.xy & 1) && !(past && proven)) {
        const int2 end = int2((size + 1) / 2);
        // An arm cut off by the edge of the screen goes on behind it. Where it comes further into the picture, so does that part.
        const int2 edge = int2(id.x + 2 >= size.x, id.y + 2 >= size.y) - int2(id.x < 2, id.y < 2);
        const float2 travel = proven ? actual : float2(0, 0);
        [loop] for (uint i = 1; i < pictures; ++i) {
            int2 q = int2(floor((id.xy + 0.5 + travel * (float(pictures - i) / pictures)) * 0.5));
            const uint steps = any(edge) ? 32 : 1;
            [loop] for (uint n = 0; n < steps && all(q >= 0) && all(q < end); ++n, q += edge) InterlockedOr(paths[q], 1u << (i - 1));
        }
    }
}
)hlsl";

// A character carried along by a third-person camera does not have the motion of stationary scenery.
// Compare current-to-previous UV motion with that predicted by the camera. At rest or without vectors,
// look for a raised foreground silhouette. A floor or a flat wall at the pivot depth is not enough.
constexpr const char* kCharacterMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; float near_o; float far_o;
    float pivot; float lin_a; float lin_b; uint radius;
    uint2 mv_size; float2 mv_scale;
    row_major float4x4 to_previous;
    uint depth_pivot; uint phases; uint phase_bit; uint compare_scene;
};
Texture2D<float> depth : register(t0);
Texture2D<float2> motion : register(t1);
Texture2D<float4> picture : register(t2);
Texture2D<float4> scene : register(t3);
RWTexture2D<float> mask : register(u0);
RWTexture2D<uint> silhouettes : register(u1);
float distance_at(int2 p)
{
    float d = depth.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0));
    return near_o / max(1.0 - d * (1.0 - near_o / far_o), 1e-6);
}
float2 velocity(float2 uv)
{
    return motion.Load(int3(min(uint2(saturate(uv) * mv_size), mv_size - 1), 0)) * mv_scale;
}
bool foreground(int2 p, float z)
{
    float2 uv = (float2(p) + 0.5) / float2(size);

    // Probe both sides at several distances so that a narrow limb and a broad torso both qualify.
    int dx = max(1, int(size.y * 0.08));
    float left = max(distance_at(p - int2(dx, 0)), distance_at(p - int2(3 * dx, 0)));
    float right = max(distance_at(p + int2(dx, 0)), distance_at(p + int2(3 * dx, 0)));
    left = max(left, distance_at(p - int2(6 * dx, 0)));
    right = max(right, distance_at(p + int2(6 * dx, 0)));
    // A wide foreground can span both outer probes. Check the same side
    // columns used to confirm the depth estimate before ruling it out.
    [branch] if (depth_pivot && uv.x > 0.085 && uv.x < 0.915) {
        left = max(left, distance_at(int2(size.x * 0.085, p.y)));
        right = max(right, distance_at(int2(size.x * 0.915, p.y)));
    }
    bool silhouette = min(left, right) > z * 1.09;
    [branch] if (mv_size.x != 0) {
        float4 prev = mul(float4(uv * float2(2,-2) + float2(-1,1), lin_a + lin_b / z, 1), to_previous);
        float2 sample_uv = velocity(uv);
        if (prev.w > 1e-5 && all(abs(sample_uv) <= 1.0)) {
            float2 expected = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5 - uv) * size;
            float2 actual = sample_uv * size;
            float speed = length(expected);
            float residual = length(actual - expected);
            float noise = max(2.5, size.y * 0.0025);
            if (speed > noise && residual < max(noise * 0.6, speed * 0.12)) {
                // Orbiting a stationary player also gives it the motion of
                // a static point. Keep a raised silhouette near the pivot
                // when the distant scene moves much faster. A weapon on
                // the camera side of the pivot can move the other way
                // just as fast. A pan past a post has neither cue.
                float4 sky = prev - to_previous[2] * (lin_b / z);
                float2 far_motion = (sky.xy / max(sky.w, 1e-5) * float2(0.5,-0.5) + 0.5 - uv) * size;
                float far_speed = length(far_motion);
                bool slow = far_speed > 1.5 * speed;
                bool opposite = z < pivot && dot(expected, far_motion) < -0.75 * speed * far_speed;
                silhouette = silhouette && z >= 0.40 * pivot && sky.w > 1e-5 && far_speed > noise * 2 && (slow || opposite);
            }
            else if (!silhouette && residual > max(noise, speed * 0.24)) {
                // A zero-filled vector texture must not turn the entire floor into a stationary foreground.
                float2 offset = float2(3 * dx, 0) / size;
                float2 a = velocity(uv - offset), b = velocity(uv + offset);
                bool neighbours = (all(abs(a) <= 1) && length((a - sample_uv) * size) > noise) ||
                                  (all(abs(b) <= 1) && length((b - sample_uv) * size) > noise);
                silhouette = neighbours && (length(actual) < speed * 0.8 || max(left, right) > z * 1.05);
            }
        }
    }
    return silhouette;
}
float subject_fade(uint2 p)
{
    float2 uv = (float2(p) + 0.5) / size;
    return smoothstep(0.18, 0.20, min(uv.x, 1 - uv.x)) * smoothstep(0.12, 0.14, uv.y);
}
uint classify(int2 p)
{
    float2 uv = (float2(p) + 0.5) / size;
    // Bound the silhouette seeds before dilation and FG projection. Keep
    // the height-based limit too, so ultrawide views do not admit distant objects.
    float z = distance_at(p);
    bool keep = false;
    [branch] if (abs(uv.x - 0.5) <= min(0.32, 0.67 * size.y / size.x) && uv.y >= 0.12 &&
                 z >= pivot * 0.40 && z <= pivot * 1.45 && z < far_o * 0.99)
        keep = foreground(p, z);
    return keep ? 1 : 0;
}
// Cover fine edges lost when upscaling depth. Include adjacent tiles so no seams appear at group boundaries.
static const int border = 3;
static const uint tile_size = 16 + 2 * border;
groupshared uint tile[tile_size][tile_size];
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    for (uint i = gi; i < tile_size * tile_size; i += 256) {
        int2 k = int2(i % tile_size, i / tile_size);
        int2 p = clamp(int2(group.xy * 16) + k - border, int2(0, 0), int2(size) - 1);
        tile[k.y][k.x] = classify(p);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= size)) return;
    // The game vectors describe the rendered endpoint -> previous render.
    // Project only actual foreground samples, never their dilated neighbours
    // (whose vectors often belong to the moving scenery). Overlapping
    // projections must preserve every phase, including very thin weapons.
    [branch] if (phases && tile[tid.y + border][tid.x + border]) {
        float2 delta = velocity((float2(id.xy) + 0.5) / size) * size;
        bool valid = all(abs(delta) <= size.y * 0.25);
        if (!all(abs(delta) <= size.y * 0.08)) delta = 0;
        // Only this pixel writes the displacement. Splats from its
        // neighbours only set bits 0..7, irrespective of draw order.
        uint2 packed = uint2(int2(round(clamp(delta, -1023, 1023))) + 1024);
        uint here = valid ? ((packed.x << 10) | (packed.y << 21)) : 256u;
        [loop] for (uint i = 1; i < phases; ++i) {
            int2 q = int2(id.xy) + int2(round(delta * (float(phases - i) / phases)));
            if (all(q == int2(id.xy))) here |= 1u << (i - 1);
            else if (all(uint2(q) < size)) InterlockedOr(silhouettes[q], 1u << (i - 1));
        }
        InterlockedOr(silhouettes[id.xy], here | (1u << (phases - 1)));
    }
    uint keep = 0;
    for (uint y = border - radius; y <= border + radius; ++y)
        for (uint x = border - radius; x <= border + radius; ++x)
            keep |= tile[tid.y + y][tid.x + x];
    mask[id.xy] = keep ? subject_fade(id.xy) : 0.0;
}

// The generated colour can disagree with both the motion vector and
// the endpoint (notably on hair, sleeves and a weapon during an orbit).
// Look for a local match on BOTH sides of the rendered silhouette. A
// similar colour alone must not turn a strip of scenery into a player.
groupshared uint edge_votes, best_match, refined_match, nearest_motion;
groupshared float3 samples[16];
float portion()
{
    return (phases - 1 - firstbitlow(phase_bit)) / float(phases);
}
int2 predicted(uint word)
{
    return -int2(round((int2((word >> 10) & 2047, word >> 21) - 1024) * portion()));
}
float colour_error(float3 a, float3 b)
{
    float3 diff = abs(a - b) / max(1, max(abs(a), abs(b)));
    return max(diff.r, max(diff.g, diff.b));
}
int2 probe(uint n) { return int2(n & 3, n >> 2) * 4 + 2; }
int2 shift_at(uint n, int step_size)
{
    return (int2(n & 31, n >> 5) - int2(16, 8)) * step_size;
}
uint match_score(int2 base, int2 delta, uint endpoint, uint stride)
{
    float votes = 0;
    [unroll] for (uint j = 0; j < 16; j += stride) {
        uint i = j + ((j >> 2) & (stride - 1));
        int2 q = clamp(base + probe(i) + delta, int2(0,0), int2(size)-1);
        float err = colour_error(samples[i], scene.Load(int3(q,0)).rgb);
        if (silhouettes[q] & endpoint) votes += max(-0.45, 1 - 10 * err);
    }
    return uint(max(0, votes) * 256 * stride);
}
float patch_error(int2 p, int2 offset)
{
    int2 hi = int2(size) - 1;
    float total = 0;
    [unroll] for (int i = 0; i < 4; ++i) {
        int s = (i & 1) ? 2 : -2;
        int2 q = p + (i < 2 ? int2(s, 0) : int2(0, s));
        float3 a = picture.Load(int3(clamp(q, int2(0,0), hi), 0)).rgb;
        float3 b = scene.Load(int3(clamp(q + offset, int2(0,0), hi), 0)).rgb;
        total += min(0.13, colour_error(a,b));
    }
    return total * 0.25;
}
bool align_character(int2 p, uint bits, uint endpoint, int2 delta, uint score)
{
    bool projected = (bits & phase_bit) != 0;
    bool rendered = (bits & endpoint) != 0;
    float3 c = picture.Load(int3(p, 0)).rgb;
    float same = colour_error(c, scene.Load(int3(p, 0)).rgb);
    int2 q = clamp(p + delta, int2(0,0), int2(size)-1);
    bool found = (silhouettes[q] & endpoint) != 0;
    float err = colour_error(c, scene.Load(int3(q, 0)).rgb);
    bool keep = projected && found && (err <= 0.065 || (score >= 1670 && err < 0.20));
    [branch] if (found && !keep && score >= 430 && err < 0.095)
        keep = (score >= 2000 && err < 0.045) || patch_error(p,delta) < (projected ? 0.075 : 0.041);
    // A thin edge can fall between the four-pixel probes. Complete
    // only exact, high-contrast matches either side of the estimate.
    [branch] if (!keep && !found && err > 0.12) {
        [unroll] for (int i = 0; i < 4; ++i) {
            int2 v = i < 2 ? int2(1,0) : int2(0,1);
            int2 a = clamp(q + (i & 1 ? 3 : -3) * v, int2(0,0), int2(size)-1);
            keep = keep || ((silhouettes[a] & endpoint) && colour_error(c, scene.Load(int3(a,0)).rgb) < 0.022);
        }
    }
    if (rendered && same < 0.012) keep = true;
    return keep;
}

// One word per pixel for a whole FG group. Clear it before projection,
// then select a silhouette for each generated picture without retaining
// any of the game's textures after the first present.
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void phase(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    if (!phase_bit) {
        if (all(id.xy < size)) silhouettes[id.xy] = 0;
        return;
    }
    uint endpoint = 1u << (phases - 1);
    int step_size = clamp(int(size.y * 0.00285 * portion() + 0.5), 1, 8);
    int2 reach = int2(16,8) * step_size;
    int2 base = int2(group.xy * 16);
    // Sparsely test the neighbourhood once per tile. Only tiles near
    // a silhouette need a full-resolution colour comparison.
    if (gi == 0) edge_votes = best_match = refined_match = nearest_motion = 0;
    GroupMemoryBarrierWithGroupSync();
    [branch] if (compare_scene) {
        int2 q = base - reach + int2((tid.xy * uint2(15 + 2 * reach) + 7u) / 15u);
        uint word = silhouettes[clamp(q, int2(0, 0), int2(size) - 1)];
        InterlockedOr(edge_votes, ((word & endpoint) ? 1 : 2) | ((word & phase_bit) ? 0 : 2) | (word & 256u));
        if (word >> 10) {
            int2 d = q - predicted(word) - base - 8;
            uint distance = min(1023u, uint(abs(d.x) + abs(d.y)));
            InterlockedMax(nearest_motion, ((1023u - distance) << 22) | (word >> 10));
        }
        if (gi < 16) samples[gi] = picture.Load(int3(min(base + probe(gi), int2(size)-1),0)).rgb;
    }
    GroupMemoryBarrierWithGroupSync();
    int2 prior = predicted(nearest_motion << 10);
    if (!nearest_motion) prior = 0;
    bool compare_edge = edge_votes == 3 && nearest_motion != 0;
    [branch] if (compare_edge) {
        uint winner = 0;
        [unroll] for (uint n = gi; n < 512; n += 256) {
            int2 d = n == 0 ? prior : shift_at(n, step_size);
            uint score = match_score(base, d, endpoint, 2);
            winner = max(winner, ((score + (n == 0 ? 128u : 0u)) << 18) | ((511u - uint(abs(d.x)+abs(d.y))) << 9) | n);
        }
        InterlockedMax(best_match, winner);
    }
    GroupMemoryBarrierWithGroupSync();
    uint coarse = best_match;
    int2 delta = (coarse & 511) ? shift_at(coarse & 511, step_size) : prior;
    [branch] if (compare_edge && gi < 121) {
        int2 d = delta + int2(gi % 11, gi / 11) - 5;
        uint score = match_score(base, d, endpoint, 1);
        InterlockedMax(refined_match, (score << 18) | ((1023u - uint(abs(d.x)+abs(d.y))) << 8) | gi);
    }
    GroupMemoryBarrierWithGroupSync();
    if (refined_match) {
        uint fine = refined_match & 255;
        delta += int2(fine % 11, fine / 11) - 5;
    }
    for (uint i = gi; i < tile_size * tile_size; i += 256) {
        int2 k = int2(i % tile_size, i / tile_size);
        int2 p = clamp(int2(group.xy * 16) + k - border, int2(0, 0), int2(size) - 1);
        uint b = silhouettes[p];
        bool keep = (b & phase_bit) != 0;
        [branch] if (compare_edge) {
            keep = align_character(p, b, endpoint, delta, refined_match >> 18);
            [branch] if (!keep && (b & phase_bit)) {
                int2 q = clamp(p + prior, int2(0,0), int2(size)-1);
                float err = colour_error(picture.Load(int3(p,0)).rgb, scene.Load(int3(q,0)).rgb);
                keep = (silhouettes[q] & endpoint) && (err < 0.046 || (err < 0.09 && patch_error(p,prior) < 0.075));
            }
        }
        else if (!keep && compare_scene && (b & endpoint)) {
            float3 a = picture.Load(int3(p, 0)).rgb;
            float3 c = scene.Load(int3(p, 0)).rgb;
            keep = all(abs(a - c) < 0.035 * max(1, abs(c)));
        }
        tile[k.y][k.x] = keep;
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= size)) return;
    uint keep = 0;
    for (uint y = border - radius; y <= border + radius; ++y)
        for (uint x = border - radius; x <= border + radius; ++x)
            keep |= tile[tid.y + y][tid.x + x];
    mask[id.xy] = keep ? subject_fade(id.xy) : 0.0;
}
)hlsl";

// A generated picture can carry the UI of either render. Count evidence
// at old-only and new-only glyphs, skipping static text and transparent
// panels. Never copy the previous picture's RGB to the current output.
constexpr const char* kMatchHud = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; };
Texture2D<float> current_alpha : register(t0);
Texture2D<float4> old_layer : register(t1);
Texture2D<float4> picture : register(t2);
RWByteAddressBuffer counts : register(u0);
groupshared uint trials, matches, arrivals;
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) trials = matches = arrivals = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < size)) {
        int3 p = int3(id.xy, 0);
        float a = current_alpha.Load(p);
        float4 layer = old_layer.Load(p);
        float old = layer.a;
        if (a >= 0.9 && old <= 0.1) InterlockedAdd(arrivals, 1);
        [branch] if (old >= 0.9 && a <= 0.1) {
            float3 ref = layer.rgb / old;
            float3 diff = abs(picture.Load(p).rgb - ref);
            InterlockedAdd(trials, 1);
            if (all(diff <= (0.035 + 0.5 * (1 - old)) * max(1, abs(ref)))) InterlockedAdd(matches, 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        if (trials) counts.InterlockedAdd(8, trials);
        if (matches) counts.InterlockedAdd(12, matches);
        if (arrivals) counts.InterlockedAdd(16, arrivals);
    }
}
)hlsl";

// Writes the warped picture into a back buffer (the game's, or the overlay's; any format), optionally
// tinting the HUD coverage (magenta) or the no-warp mask (green). `convert` turns the game's encoding into
// the overlay's when the overlay could not use the game's colour space: 1 = HDR10 (PQ, BT.2020) to scRGB,
// 2 = sRGB to scRGB.
constexpr const char* kBlit = R"hlsl(
#define RS "RootConstants(num32BitConstants=8, b0), CBV(b1, flags = DATA_VOLATILE), DescriptorTable(SRV(t0, numDescriptors=5), visibility=SHADER_VISIBILITY_PIXEL)"
cbuffer Params : register(b0) { uint debug_view; uint convert; float2 size; float strength; uint max_hud_pixels; uint mask_slot; uint mask_flags; };
// Latewarp's matrix buffer of this warp (row vectors): the shown view's clip space -> the drawn picture's, and back.
cbuffer Cameras : register(b1) { row_major float4x4 to_drawn; row_major float4x4 from_drawn; };
Texture2D<float4> warped : register(t0);
Texture2D<float4> ui : register(t1);
Texture2D<float4> mask : register(t2);
Buffer<uint> mask_count : register(t3);
Texture2D<float4> previous_mask : register(t4); // R8 difference or a rendered Streamline layer
struct V { float4 pos : SV_Position; };
[RootSignature(RS)]
V vs_main(uint id : SV_VertexID)
{
    V o;
    const float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 pq_to_nits(float3 n)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 p = pow(saturate(n), 1.0 / m2);
    return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float3 srgb_to_linear(float3 c)
{
    return c <= 0.04045 ? c / 12.92 : pow((abs(c) + 0.055) / 1.055, 2.4);
}
bool scene_pixel(int3 p)
{
    // In the paired path the warped texture is still entirely HUD-less.
    return ((mask_flags & 4) || ui.Load(p).a <= 0.001) && mask.Load(p).r < 0.5;
}
void edge_smear(int2 p, inout float3 here)
{
    [branch] if (strength <= 0) return;
    const float2 at = float2(p) + 0.5;
    const float2 ndc = at / size * float2(2, -2) + float2(-1, 1);
    const float4 from = mul(float4(ndc, 0.99999, 1.0), to_drawn);
    if (from.w <= 1e-6) return;
    const float2 source = from.xy / from.w;
    const float2 motion = (source - ndc) * size * float2(0.5, -0.5);
    const float shift = length(motion);
    const float2 excess = (abs(source) - 1) * size * 0.5;
    const float soft = max(3.0, shift * 0.2);
    const float amount = smoothstep(-soft, soft, max(excess.x, excess.y)) * saturate(strength);
    [branch] if (shift < 0.5 || amount <= 0 || !scene_pixel(int3(p, 0))) return;

    // Filter around each output pixel along its own motion. Reject off-screen
    // taps rather than piling samples onto a single row or column.
    const float2 inward = -motion / shift * min(shift * (0.5 + strength), 240.0);
    const float jitter = frac(52.9829189 * frac(dot(at, float2(0.06711056, 0.00583715))));
    float3 sum = 0;
    float weight = 0;
    [loop] for (int i = 0; i < 16; ++i) {
        const float2 q = at + inward * ((i + jitter) * (1.5 / 16.0) - 0.5);
        if (all(q >= 0) && all(q < size) && scene_pixel(int3(q, 0))) {
            sum += warped.Load(int3(q, 0)).rgb;
            weight += 1;
        }
    }
    if (weight > 0) here = lerp(here, sum / max(weight, 1.0), amount);
}
// Check the mask on the GPU before applying it, even to the first picture of a group.
// A mismatch must never replace an interpolated scene with a rendered one.
struct Composed { float4 color : SV_Target0; float4 ui : SV_Target1; };
// Narrow antialiased strokes may have no colour history. Across a contrast
// edge only accept a side if the other would require out-of-gamut ink.
float3 stroke_background(int3 p, float3 fallback, float3 shown, float opacity)
{
    float3 result = fallback;
    [unroll] for (int axis = 0; axis < 2; ++axis) {
        int3 step = axis ? int3(0, 1, 0) : int3(1, 0, 0);
        int3 lo = p, hi = p;
        bool left = true, right = true;
        [loop] for (int i = 0; i < 6; ++i) {
            if (left) lo -= step;
            if (right) hi += step;
            left = mask.Load(lo).r > 0;
            right = mask.Load(hi).r > 0;
            if (!left && !right) break;
        }
        if (!left && !right && all(lo.xy >= 0) && all(hi.xy < size)) {
            float3 a = warped.Load(lo).rgb, b = warped.Load(hi).rgb;
            if (all(abs(a - b) < 0.012)) {
                result = (a + b) * 0.5;
                break;
            }
            float3 ink_a = shown - (1 - opacity) * a;
            float3 ink_b = shown - (1 - opacity) * b;
            bool fits_a = all(ink_a >= -0.008) && all(ink_a <= opacity + 0.008);
            bool fits_b = all(ink_b >= -0.008) && all(ink_b <= opacity + 0.008);
            if (fits_a != fits_b) {
                result = fits_a ? a : b;
                break;
            }
        }
    }
    return result;
}
[RootSignature(RS)]
Composed ps_compose(V i)
{
    const int3 p = int3(i.pos.xy, 0);
    const float4 m = warped.Load(p);
    [branch] if (mask_flags & 16) {
        // Choose one complete layer. Deciding independently per pixel
        // splits outlines and freezes the background at the other position.
        bool prior = false;
        [branch] if (mask_flags & 1) {
            uint tests = mask_count[2];
            prior = tests >= 12 && mask_count[3] * 4 >= tests * 3 && mask_count[4] >= 8;
        }
        float a = mask.Load(p).r;
        float4 old = 0;
        [branch] if (mask_flags & 1) {
            old = previous_mask.Load(p);
            if (prior) a = old.a;
        }
        Composed o;
        o.color = float4(m.rgb, 1);
        o.ui = 0;
        if (a == 0) return o;
        float3 under = ui.Load(p).rgb;
        // A generated frame can have a different background from the
        // HUD-less render. Bound the latter to colours that could have
        // produced this pixel. Floating-point scRGB can exceed [0,1].
        float t = 1 - a;
        [branch] if (!(mask_flags & 32) && t > 0.02) {
            [branch] if ((mask_flags & 64) && !prior && abs(a - old.a) >= 0.002)
                under = stroke_background(p, under, m.rgb, a);
            under = clamp(under, (m.rgb - a) / t, m.rgb / t);
            // A stable translucent HUD over a moving scene. Only use
            // calibrated ink if all three channels yield a plausible
            // current background. The current picture still determines
            // the final colour, including any change in the HUD itself.
            if (abs(a - old.a) < 0.002 && old.a > 0 && t > 0.08) {
                float3 recovered = (m.rgb - old.rgb) / t;
                if (all(recovered >= -0.008 && recovered <= 1.008))
                    under = saturate(recovered);
            }
        }
        o.color.rgb = under;
        o.ui = float4(m.rgb - t * under, a);
        return o;
    }
    [branch] if (mask_flags & 4) {
        const float4 layer = mask.Load(p);
        const float a = layer.a;
        Composed split;
        split.color = float4(m.rgb, 1);
        split.ui = 0;
        if (a == 0) return split;
        // Recover the background from the current picture, not the pose of
        // the rendered frame. Near opaque letters division amplifies 8-bit
        // quantization, so use the clean scene to fill just those holes.
        // In a turn that scene shows another view than a generated picture: take it from where its camera saw this
        // direction. The warp would otherwise move a patch of the wrong scenery out from behind the HUD.
        int3 at = p;
        [branch] if (mask_flags & 128) {
            const float2 ndc = i.pos.xy / size * float2(2, -2) + float2(-1, 1);
            const float4 to = mul(float4(ndc, 0.99999, 1.0), from_drawn);
            if (to.w > 1e-6) {
                const float2 q = (to.xy / to.w * float2(0.5, -0.5) + 0.5) * size;
                if (all(q >= 0) && all(q < size)) at.xy = int2(q);
            }
        }
        const float3 scene = ui.Load(at).rgb;
        // UI missing from the game's tag (see the DLSS-G input pass): a generated picture has it wrong or not at all.
        // Show the same layer over the clean scene in every picture of the group.
        [branch] if (a < 0.49 && min(layer.r, min(layer.g, layer.b)) > a + 0.01) {
            split.color.rgb = scene;
            split.ui = float4(1 - layer.rgb, a);
            return split;
        }
        float t = 1 - a;
        float3 background = scene;
        [branch] if (a < 0.98) {
            const float3 ink = (mask_flags & 8) ? layer.rgb : clamp(m.rgb - t * scene, 0, a);
            const float3 recovered = (m.rgb - ink) / t;
            // If the current UI changed, clipping individual channels to
            // black or white would send a coloured silhouette into the warp.
            // Reject that estimate as a whole and fill from the clean scene.
            const float3 excess = max(-recovered, recovered - 1);
            const float miss = max(excess.r, max(excess.g, excess.b));
            const float fill = max(smoothstep(0.80, 0.98, a), smoothstep(0.01, 0.04, miss));
            background = lerp(saturate(recovered), scene, fill);
            // A hole filled from another pose cannot supply the colour
            // behind a glyph. Keep just that fraction of this pixel fixed.
            t *= 1 - fill;
        } else t = 0;
        split.color.rgb = background;
        // Recompose to the current picture exactly at zero displacement.
        split.ui = float4(m.rgb - t * background, 1 - t);
        return split;
    }
    float a = 0;
    [branch] if (mask_count[mask_slot] <= max_hud_pixels)
        a = mask.Load(p).r;
    else if ((mask_flags & 1) && mask_count[mask_slot ^ 1] <= max_hud_pixels)
        a = previous_mask.Load(p).r;
    else if (mask_flags & 2) {
        // Both candidates failed. Keep this picture stationary for every repeat.
        // Neither the mismatched scene nor the previous frame should be visible.
        Composed original;
        original.color = original.ui = float4(m.rgb, 1.0);
        return original;
    }
    const float3 under = ui.Load(p).rgb;
    Composed o;
    o.color = float4(lerp(m.rgb, under, a), 1.0);
    o.ui = float4(m.rgb * a, a);
    return o;
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target
{
    const int3 p = int3(i.pos.xy, 0);
    float4 c = warped.Load(p);
    edge_smear(p.xy, c.rgb);
    if (mask_flags & 4) {
        float4 layer = ui.Load(p);
        c.rgb = layer.rgb + (1 - layer.a) * c.rgb;
    }
    const float peak = max(1.0, max(c.r, max(c.g, c.b)));
    if (debug_view == 1) c.rgb = lerp(c.rgb, float3(1, 0, 1) * peak, 0.6 * ui.Load(p).a);
    else if (debug_view == 2) c.rgb = lerp(c.rgb, float3(0, 1, 0) * peak, 0.6 * mask.Load(p).r);
    if (convert == 1)
    {
        const float3x3 bt2020_to_bt709 = float3x3(1.6605, -0.5876, -0.0728, -0.1246, 1.1329, -0.0083, -0.0182, -0.1006, 1.1187);
        c.rgb = mul(bt2020_to_bt709, pq_to_nits(c.rgb)) / 80.0;
    }
    else if (convert == 2)
    {
        c.rgb = srgb_to_linear(c.rgb);
    }
    return float4(c.rgb, 1.0);
}
)hlsl";

#undef R2W_CS_RS

}  // namespace r2w::shaders
