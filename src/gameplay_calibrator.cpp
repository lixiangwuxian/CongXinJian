#include "gameplay_calibrator.hpp"

#include "config.hpp"
#include "main.hpp"
#include "offset_controller.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>

namespace {

using Vec3 = UnityEngine::Vector3;
using Quat = UnityEngine::Quaternion;
using XRNode = UnityEngine::XR::XRNode;
using SteadyClock = std::chrono::steady_clock;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kDegToRad = kPi / 180.0f;

// Fixed right-handed orthonormal triad in saber-local frame (MenuHandle -40° X):
//   e3 = blade forward axis (kSaberFwd)
//   e1 = local right (1, 0, 0), perpendicular to e3
//   e2 = local up (0, cos40°, -sin40°), perpendicular to e3 and e1 (e1 x e2 = e3)
// Any rotation theta1*e1 + theta2*e2 right-multiplied onto handCfg.rotation lies strictly
// in the 2D tangent plane of the blade direction sphere S^2 -> mathematically ZERO blade roll.
constexpr Vec3 kSaberE1{1.0f, 0.0f, 0.0f};
constexpr Vec3 kSaberE2{0.0f, kSaberFwdZ, -kSaberFwdY};
constexpr Vec3 kSaberE3{kSaberFwdX, kSaberFwdY, kSaberFwdZ};

// ── Live In-Game Auto-Tune (2D SO(3) Tangent-Plane Cut-Center Solver) ───
constexpr double kHuberDeltaM = 0.15;
constexpr int kLiveCutBatch = 24;
constexpr double kLiveLambdaReg = 2.0;
constexpr double kLiveMinEig = 1.5;
constexpr double kLiveSnrThresh = 1.8;
constexpr double kLiveDeadbandM = 0.020;
constexpr double kLiveCutGain = 0.45;
constexpr float kMaxLiveCutStepDeg = 2.5f;

// ── Live Forward-Vertical Pitch-Envelope Fallback (Pure-Vertical Maps ONLY) ──
// Threshold 0.85 = cos(31.8°), cleanly separating cardinal vertical/horizontal
// cuts from 45° diagonal cuts (|nx| = |ny| = 0.7071).
constexpr float kCardinalNormalThresh = 0.85f;
constexpr float kMinPitchOmega = 3.0f;
constexpr float kMinPitchBladeFwdZ = 0.25f;
constexpr float kMinPitchAxisFwdZ = 0.50f;
constexpr float kMinPitchVertOmegaRatio = 0.85f;
constexpr int kMaxNonVertPctForPitchFallback = 15;

constexpr uint32_t kLivePitchBatchFrames = 600;
constexpr uint32_t kLivePitchMaxWindowFrames = 1400;
constexpr int kLivePitchMinCuts = 25;
constexpr float kActivePlayWindowSec = 1.0f;
constexpr float kMaxPoseAgeSec = 0.10f;
constexpr float kMinNoteRowSpanM = 0.40f;
constexpr float kMaxLiveNoteRelYBiasM = 0.22f;
constexpr float kLivePitchDeadbandDeg = 5.0f;
constexpr float kLivePitchGain = 0.25f;
constexpr float kMaxLivePitchStepDeg = 1.5f;
constexpr float kMaxLivePitchFallbackDeg = 6.0f;

constexpr float kLiveBlendDurationSec = 0.40f;
constexpr float kMaxLiveCumulativeDeg = 18.0f;

constexpr int kPitchBins = 180;

// ── Pure-C++ 3D math (zero IL2CPP calls) ────────────────────────────────

bool IsFiniteVec3(Vec3 const& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool IsValidQuat(Quat const& q) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return std::isfinite(n2) && n2 > 1e-6f;
}

Vec3 Add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Scale(Vec3 v, float s) { return {v.x * s, v.y * s, v.z * s}; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
float Len(Vec3 v) { return std::sqrt(Dot(v, v)); }

Vec3 Normalise(Vec3 v) {
    float l = Len(v);
    return l > 1e-6f ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0, 0, 0};
}

Quat QMul(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Quat QInv(Quat q) {
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 < 1e-12f) return {0, 0, 0, 1};
    float inv = 1.0f / n2;
    return {-q.x * inv, -q.y * inv, -q.z * inv, q.w * inv};
}

Quat QNorm(Quat q) {
    float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-12f) return {0, 0, 0, 1};
    float inv = 1.0f / n;
    Quat out{q.x * inv, q.y * inv, q.z * inv, q.w * inv};
    if (out.w < 0.0f) {
        out.x = -out.x; out.y = -out.y; out.z = -out.z; out.w = -out.w;
    }
    return out;
}

Vec3 QRotate(Quat q, Vec3 v) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    return {
        v.x * (1.0f - 2.0f * (yy + zz)) + v.y * 2.0f * (xy - wz) + v.z * 2.0f * (xz + wy),
        v.x * 2.0f * (xy + wz) + v.y * (1.0f - 2.0f * (xx + zz)) + v.z * 2.0f * (yz - wx),
        v.x * 2.0f * (xz - wy) + v.y * 2.0f * (yz + wx) + v.z * (1.0f - 2.0f * (xx + yy)),
    };
}

Quat AngleAxisRad(Vec3 unitAxis, float angleRad) {
    float half = angleRad * 0.5f;
    float s = std::sin(half);
    float c = std::cos(half);
    return QNorm({unitAxis.x * s, unitAxis.y * s, unitAxis.z * s, c});
}

Quat LocalTangentToQuat(float theta1Rad, float theta2Rad) {
    Vec3 rotVec = Add(Scale(kSaberE1, theta1Rad), Scale(kSaberE2, theta2Rad));
    float ang = Len(rotVec);
    if (!std::isfinite(ang) || ang < 1e-6f) {
        return {0.0f, 0.0f, 0.0f, 1.0f};
    }
    return AngleAxisRad(Scale(rotVec, 1.0f / ang), ang);
}

Quat QSlerp(Quat a, Quat b, float t) {
    a = QNorm(a);
    b = QNorm(b);
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f) {
        d = -d;
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    if (d > 0.9995f) {
        return QNorm({
            a.x + t * (b.x - a.x),
            a.y + t * (b.y - a.y),
            a.z + t * (b.z - a.z),
            a.w + t * (b.w - a.w),
        });
    }
    float theta0 = std::acos(std::clamp(d, -1.0f, 1.0f));
    float sin0 = std::sin(theta0);
    float s0 = std::sin((1.0f - t) * theta0) / sin0;
    float s1 = std::sin(t * theta0) / sin0;
    return QNorm({
        s0 * a.x + s1 * b.x,
        s0 * a.y + s1 * b.y,
        s0 * a.z + s1 * b.z,
        s0 * a.w + s1 * b.w,
    });
}

float QuatAngleDeg(Quat a, Quat b) {
    a = QNorm(a);
    b = QNorm(b);
    float d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * std::acos(std::clamp(d, 0.0f, 1.0f)) * kRadToDeg;
}

float HistogramPercentile(uint32_t const hist[kPitchBins], uint32_t total, float pct) {
    if (total == 0) return 0.0f;
    double target = static_cast<double>(total) * static_cast<double>(pct);
    double accum = 0.0;
    for (int i = 0; i < kPitchBins; ++i) {
        double next = accum + static_cast<double>(hist[i]);
        if (next >= target) {
            double frac = (hist[i] > 0) ? (target - accum) / static_cast<double>(hist[i]) : 0.5;
            return static_cast<float>(-90.0 + static_cast<double>(i) + frac);
        }
        accum = next;
    }
    return 90.0f;
}

// ── O(1) 2D Blade-Tangent Cut-Center Least-Squares Accumulator & Solver ──

struct TangentAccum2D {
    double h00{0.0}, h01{0.0}, h11{0.0};
    double g0{0.0}, g1{0.0};
    double sumD2{0.0};
    double sumW{0.0};
    int count{0};
    int vertCount{0};
    int horizCount{0};
    int diagCount{0};

    void Reset() {
        h00 = h01 = h11 = 0.0;
        g0 = g1 = 0.0;
        sumD2 = sumW = 0.0;
        count = vertCount = horizCount = diagCount = 0;
    }

    // cat: 0=Vertical, 1=Horizontal, 2=Diagonal/Curved/Arc
    void Add(float dSignedM, float j0, float j1, int cat) {
        double d = static_cast<double>(dSignedM);
        double ad = std::fabs(d);
        double w = (ad <= kHuberDeltaM) ? 1.0 : (kHuberDeltaM / ad);
        double a = static_cast<double>(j0);
        double b = static_cast<double>(j1);
        h00 += w * a * a;
        h01 += w * a * b;
        h11 += w * b * b;
        g0 += w * d * a;
        g1 += w * d * b;
        sumD2 += w * d * d;
        sumW += w;
        ++count;
        if (cat == 0) ++vertCount;
        else if (cat == 1) ++horizCount;
        else ++diagCount;
    }
};

struct TangentSolveResult {
    bool valid{false};
    int axesObserved{0};
    float theta1Rad{0.0f};
    float theta2Rad{0.0f};
    float totalDeg{0.0f};
    float ev1{0.0f}, ev2{0.0f};
    float z1{0.0f}, z2{0.0f};
    float eff1Cm{0.0f}, eff2Cm{0.0f};
};

int CountObservedAxes(TangentAccum2D const& acc, double minEig) {
    if (acc.sumW < 3.0) return 0;
    double a = acc.h00, b = acc.h01, c = acc.h11;
    double tr = a + c;
    double diff = a - c;
    double disc = std::sqrt(diff * diff + 4.0 * b * b);
    double ev1 = std::max(0.0, 0.5 * (tr + disc));
    double ev2 = std::max(0.0, 0.5 * (tr - disc));
    int axes = 0;
    if (ev1 >= minEig) ++axes;
    if (ev2 >= minEig) ++axes;
    return axes;
}

TangentSolveResult SolveTangent2D(TangentAccum2D const& acc,
                                  int minCount,
                                  double lambdaReg,
                                  double minEig,
                                  double snrThresh,
                                  double deadbandM,
                                  double gain,
                                  float maxStepDeg) {
    TangentSolveResult out{};
    if (acc.count < minCount || acc.sumW < 3.0) return out;

    double a = acc.h00, b = acc.h01, c = acc.h11;
    double tr = a + c;
    double diff = a - c;
    double disc = std::sqrt(diff * diff + 4.0 * b * b);
    double ev1 = std::max(0.0, 0.5 * (tr + disc));
    double ev2 = std::max(0.0, 0.5 * (tr - disc));

    double phi = (std::fabs(b) > 1e-12)
        ? 0.5 * std::atan2(2.0 * b, diff)
        : ((a >= c) ? 0.0 : static_cast<double>(kPi) * 0.5);
    double v1x = std::cos(phi), v1y = std::sin(phi);
    double v2x = -v1y,          v2y = v1x;

    double det = (a + lambdaReg) * (c + lambdaReg) - b * b;
    if (!std::isfinite(det) || det < 1e-12) return out;

    double thFit0 = -((c + lambdaReg) * acc.g0 - b * acc.g1) / det;
    double thFit1 = -(-b * acc.g0 + (a + lambdaReg) * acc.g1) / det;
    double quad = thFit0 * (a * thFit0 + b * thFit1) + thFit1 * (b * thFit0 + c * thFit1);
    double rss = std::max(0.0, acc.sumD2 + 2.0 * (acc.g0 * thFit0 + acc.g1 * thFit1) + quad);
    double sigma = std::max(0.05, std::sqrt(rss / std::max(1.0, acc.sumW - 2.0)));

    double maxStepRad = static_cast<double>(maxStepDeg * kDegToRad);
    double step0 = 0.0, step1 = 0.0;

    auto evalAxis = [&](double ev, double vx, double vy, float& outEv, float& outZ, float& outEffCm) {
        outEv = static_cast<float>(ev);
        if (ev < minEig) return;
        ++out.axesObserved;
        double pg = vx * acc.g0 + vy * acc.g1;
        double z = std::fabs(pg) / (sigma * std::sqrt(ev));
        double effM = std::fabs(pg) / std::sqrt(ev * std::max(1.0, acc.sumW));
        outZ = static_cast<float>(z);
        outEffCm = static_cast<float>(effM * 100.0);
        if (z >= snrThresh && effM >= deadbandM) {
            double thK = std::clamp((-pg / (ev + lambdaReg)) * gain, -maxStepRad, maxStepRad);
            step0 += thK * vx;
            step1 += thK * vy;
        }
    };

    evalAxis(ev1, v1x, v1y, out.ev1, out.z1, out.eff1Cm);
    evalAxis(ev2, v2x, v2y, out.ev2, out.z2, out.eff2Cm);

    double mag = std::hypot(step0, step1);
    if (mag > maxStepRad && mag > 1e-9) {
        double scale = maxStepRad / mag;
        step0 *= scale;
        step1 *= scale;
        mag = maxStepRad;
    }

    if (!std::isfinite(step0) || !std::isfinite(step1) || !std::isfinite(mag)) {
        return TangentSolveResult{};
    }

    out.valid = (out.axesObserved > 0);
    out.theta1Rad = static_cast<float>(step0);
    out.theta2Rad = static_cast<float>(step1);
    out.totalDeg = static_cast<float>(mag) * kRadToDeg;
    return out;
}

// ── Per-hand O(1) live auto-tune state ──────────────────────────────────

struct HandAccum {
    // Inter-frame derivative state (reset on scene transitions / pauses / tracking loss)
    bool hasPrev{false};
    Quat prevSaberWorldRot{0, 0, 0, 1};

    // Latest controller & saber WORLD poses (for NoteCut Jacobian & pivot reach calc)
    bool hasLatestPose{false};
    SteadyClock::time_point latestPoseTime{};
    Quat latestRawWorldRot{0, 0, 0, 1};
    Quat latestSaberWorldRot{0, 0, 0, 1};
    Quat latestLaneWorldRot{0, 0, 0, 1};
    bool hasNoteLaneRot{false};
    Vec3 latestPivotWorld{0, 0, 0};
    Vec3 latestHiltWorld{0, 0, 0};
    float activePlayTimerSec{0.0f};

    // Live 2D blade-tangent cut-center solvers:
    //   liveCut2D           = current batch window (24 cuts)
    //   liveSongCut2D       = song-wide 2D axis observability tracker (preserved across live adjusts)
    //   everObservedTwoAxes = monotonic song-wide flag latching once 2D observability is established
    TangentAccum2D liveCut2D{};
    TangentAccum2D liveSongCut2D{};
    bool everObservedTwoAxes{false};

    // Live pure-vertical pitch-envelope fallback window
    uint32_t livePitchHist[kPitchBins]{};
    uint32_t livePitchFrames{0};
    double livePitchAxisSum[3]{0.0, 0.0, 0.0};
    float liveMinNoteY{1e9f};
    float liveMaxNoteY{-1e9f};
    double liveSumNoteRelY{0.0};
    int livePitchCuts{0};
    int livePitchNonVertCuts{0};
    float livePitchFallbackAppliedDeg{0.0f};

    // Smooth slerp transition state
    bool liveBlendActive{false};
    bool liveBlendIsPitch{false};
    float liveBlendPendingPitchTotal{0.0f};
    Quat liveBlendStartRot{0, 0, 0, 1};
    Quat liveBlendTargetRot{0, 0, 0, 1};
    float liveBlendElapsed{0.0f};
    int liveAdjustCount{0};

    void ResetDeriv() {
        hasPrev = false;
        hasLatestPose = false;
        hasNoteLaneRot = false;
        activePlayTimerSec = 0.0f;
    }

    void ResetLivePitchWindow() {
        std::memset(livePitchHist, 0, sizeof(livePitchHist));
        livePitchFrames = 0;
        livePitchAxisSum[0] = livePitchAxisSum[1] = livePitchAxisSum[2] = 0.0;
        liveMinNoteY = 1e9f;
        liveMaxNoteY = -1e9f;
        liveSumNoteRelY = 0.0;
        livePitchCuts = 0;
        livePitchNonVertCuts = 0;
    }

    // Reset sampling windows after queuing a live rotation so pre- and post-rotation cuts never mix,
    // while preserving song-wide 2D observability (liveSongCut2D & everObservedTwoAxes) so later
    // vertical sections of a multi-axis / tech map cannot erroneously trigger pure-V pitch fallback.
    void ResetLiveSamplingWindows() {
        liveCut2D.Reset();
        ResetLivePitchWindow();
        activePlayTimerSec = 0.0f;
    }

    void ResetAll() {
        *this = HandAccum{};
    }
};

HandAccum g_hands[2]{};

// Active gameplay & fail-closed live score protection state.
bool g_inGameplay = false;
bool g_allowLiveAutoCalMode = false;
bool g_liveCalAllowedThisSession = false;
bool g_usedLiveCalThisSession = false;
bool g_disabledOnceThisSession = false;
bool g_loggedFailClosedThisSession = false;
// Keep kScoreSubTag blocked through Finish-hook unwinding of a protected Standard run
// (so late-loaded mods like BeatLeader still observe disabled status), and release it
// once MainMenu loads or a non-Standard mode starts.
bool g_holdBlockUntilMenu = false;

// Song-start rotation snapshot for cumulative live auto-tune safety cap.
Quat g_liveSongStartRot[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
bool g_liveDirty = false;

// ── Runtime bridge to MetaCore (blocks BeatLeader & ScoreSaber upload) ──
using MetaSetScoreSubFn = void (*)(std::string, bool);
using MetaDisableOnceFn = void (*)(std::string);
using MetaIsDisabledFn = bool (*)();

constexpr char const* kScoreSubTag = "CongXinJian-LiveCal";
constexpr char const* kScoreSubOnceTag = "CongXinJian-Tuned";
constexpr char const* kSymSetScoreSub =
    "_ZN8MetaCore4Game18SetScoreSubmissionENSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb";
constexpr char const* kSymDisableOnce =
    "_ZN8MetaCore4Game26DisableScoreSubmissionOnceENSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE";
constexpr char const* kSymIsDisabled =
    "_ZN8MetaCore4Game25IsScoreSubmissionDisabledEv";

MetaSetScoreSubFn g_metaSetScoreSub = nullptr;
MetaDisableOnceFn g_metaDisableOnce = nullptr;
MetaIsDisabledFn g_metaIsDisabled = nullptr;
int g_lastMetaSubEnabled = -1;  // -1=unsynced, 0=disabled, 1=enabled

bool HasAllMetaCoreSymbols() {
    return g_metaSetScoreSub != nullptr &&
           g_metaDisableOnce != nullptr &&
           g_metaIsDisabled != nullptr;
}

void ResolveMetaCore() {
    if (HasAllMetaCoreSymbols()) return;

    auto tryHandle = [](void* h, bool allowNullHandle) -> bool {
        if (!allowNullHandle && h == nullptr) return false;
        auto* setFn = reinterpret_cast<MetaSetScoreSubFn>(dlsym(h, kSymSetScoreSub));
        auto* onceFn = reinterpret_cast<MetaDisableOnceFn>(dlsym(h, kSymDisableOnce));
        auto* isDisFn = reinterpret_cast<MetaIsDisabledFn>(dlsym(h, kSymIsDisabled));
        if (setFn == nullptr || onceFn == nullptr || isDisFn == nullptr) {
            return false;
        }
        g_metaSetScoreSub = setFn;
        g_metaDisableOnce = onceFn;
        g_metaIsDisabled = isDisFn;
        return true;
    };

    // Note: on Android Bionic LP64, RTLD_DEFAULT is (void*)0, so we MUST pass allowNullHandle=true.
    if (tryHandle(RTLD_DEFAULT, /*allowNullHandle=*/true)) {
        PaperLogger.info("Resolved full MetaCore score-submission API via RTLD_DEFAULT");
        return;
    }

    constexpr char const* kPaths[] = {
        "libmetacore.so",
        "/data/user/0/com.beatgames.beatsaber/files/early_mods/libmetacore.so",
        "/data/user/0/com.beatgames.beatsaber/files/libs/libmetacore.so",
    };
    for (char const* p : kPaths) {
        void* h = dlopen(p, RTLD_NOLOAD | RTLD_NOW);
        if (h == nullptr) continue;
        if (tryHandle(h, /*allowNullHandle=*/false)) {
            PaperLogger.info("Resolved full MetaCore score-submission API via '{}'", p);
            return;
        }
        // Release Bionic linker refcount when library exists but API set is incomplete.
        dlclose(h);
    }
}

// Fail-closed gate: returns true ONLY when all MetaCore score-submission APIs are
// resolved AND MetaCore confirms score submission is currently disabled.
bool EnsureScoreSubmissionBlockedForLiveCal() {
    ResolveMetaCore();
    if (!HasAllMetaCoreSymbols()) {
        if (!g_loggedFailClosedThisSession) {
            g_loggedFailClosedThisSession = true;
            PaperLogger.error(
                "MetaCore score-submission API incomplete/missing — live auto-tune BLOCKED (fail-closed)");
        }
        return false;
    }

    if (g_lastMetaSubEnabled != 0) {
        g_metaSetScoreSub(std::string(kScoreSubTag), false);
        g_lastMetaSubEnabled = 0;
    }
    if (!g_metaIsDisabled()) {
        g_metaSetScoreSub(std::string(kScoreSubTag), false);
        g_lastMetaSubEnabled = 0;
    }
    if (!g_metaIsDisabled()) {
        if (!g_loggedFailClosedThisSession) {
            g_loggedFailClosedThisSession = true;
            PaperLogger.error(
                "MetaCore IsScoreSubmissionDisabled() returned false — live auto-tune BLOCKED (fail-closed)");
        }
        return false;
    }
    return true;
}

void RollbackLiveBlend(int h) {
    if (h < 0 || h > 1) return;
    auto& acc = g_hands[h];
    if (!acc.liveBlendActive) return;
    auto& cfg = GetTweakConfig();
    auto& handCfg = (h == 0) ? cfg.left : cfg.right;
    handCfg.rotation = acc.liveBlendStartRot;
    acc.liveBlendActive = false;
    acc.liveBlendIsPitch = false;
    acc.liveBlendElapsed = 0.0f;
    OffsetController::Refresh();
    PaperLogger.info("LiveAutoTune ({}): cancelled mid-blend and rolled back to pre-blend rotation",
                     h == 0 ? "L" : "R");
}

bool CommitLiveBlend(int h) {
    if (h < 0 || h > 1) return false;
    auto& acc = g_hands[h];
    if (!acc.liveBlendActive) return false;

    auto& cfg = GetTweakConfig();
    if (!cfg.enabled || !cfg.liveAutoCal || !g_liveCalAllowedThisSession ||
        !IsActiveSlotTrusted() ||
        !EnsureScoreSubmissionBlockedForLiveCal()) {
        g_liveCalAllowedThisSession = false;
        RollbackLiveBlend(h);
        return false;
    }

    auto& handCfg = (h == 0) ? cfg.left : cfg.right;
    handCfg.rotation = acc.liveBlendTargetRot;
    acc.liveBlendActive = false;
    acc.liveBlendElapsed = 0.0f;
    if (acc.liveBlendIsPitch) {
        acc.livePitchFallbackAppliedDeg = acc.liveBlendPendingPitchTotal;
        acc.liveBlendIsPitch = false;
    }
    acc.liveAdjustCount++;
    g_liveDirty = true;
    OffsetController::Refresh();
    return true;
}

// localRightMul=true  -> saber-local 2D tangent step: candidate = baseTarget * qDelta
// localRightMul=false -> raw-controller-space step:   candidate = qDelta * baseTarget
bool QueueLiveRotation(int h, Quat qDelta, bool localRightMul,
                       bool isPitchFallback = false, float pendingPitchTotal = 0.0f) {
    auto& cfg = GetTweakConfig();
    if (!g_inGameplay || !g_liveCalAllowedThisSession || !cfg.enabled || !cfg.liveAutoCal ||
        !IsActiveSlotTrusted()) {
        return false;
    }

    // Fail-closed: MUST confirm MetaCore score blocking BEFORE mutating any rotation state.
    if (!EnsureScoreSubmissionBlockedForLiveCal()) {
        g_liveCalAllowedThisSession = false;
        return false;
    }

    auto& acc = g_hands[h];
    if (acc.liveBlendActive) {
        return false;
    }
    auto& handCfg = (h == 0) ? cfg.left : cfg.right;

    Quat baseTarget = QNorm(handCfg.rotation);
    Quat candidate = localRightMul ? QNorm(QMul(baseTarget, qDelta)) : QNorm(QMul(qDelta, baseTarget));
    if (!IsValidQuat(candidate)) {
        return false;
    }

    // Hard per-song cumulative safety cap from song-start rotation
    float cumDeg = QuatAngleDeg(g_liveSongStartRot[h], candidate);
    if (cumDeg > kMaxLiveCumulativeDeg && cumDeg > 1e-3f) {
        float frac = kMaxLiveCumulativeDeg / cumDeg;
        candidate = QSlerp(g_liveSongStartRot[h], candidate, frac);
    }
    if (QuatAngleDeg(baseTarget, candidate) < 0.25f) {
        return false;
    }

    // Register once-per-session score disable callback (at most once per gameplay session).
    if (!g_disabledOnceThisSession) {
        g_metaDisableOnce(std::string(kScoreSubOnceTag));
        g_disabledOnceThisSession = true;
    }
    g_usedLiveCalThisSession = true;

    acc.liveBlendStartRot = baseTarget;
    acc.liveBlendTargetRot = candidate;
    acc.liveBlendElapsed = 0.0f;
    acc.liveBlendIsPitch = isPitchFallback;
    acc.liveBlendPendingPitchTotal = pendingPitchTotal;
    acc.liveBlendActive = true;

    acc.ResetLiveSamplingWindows();
    return true;
}

}  // namespace

namespace GameplayCalibrator {

void NotifyOffsetsChanged() {
    if (g_inGameplay) return;
    g_hands[0].ResetAll();
    g_hands[1].ResetAll();
    g_liveDirty = false;
}

ProtectionStatus GetScoreProtectionStatus() {
    ResolveMetaCore();
    if (!HasAllMetaCoreSymbols()) {
        return ProtectionStatus::MissingMetaCore;
    }
    if (g_inGameplay && g_allowLiveAutoCalMode) {
        return g_metaIsDisabled() ? ProtectionStatus::ActiveBlocked : ProtectionStatus::VerificationFailed;
    }
    return ProtectionStatus::ReadyInMenu;
}

bool IsScoreProtectionVerified() {
    auto st = GetScoreProtectionStatus();
    return st == ProtectionStatus::ActiveBlocked || st == ProtectionStatus::ReadyInMenu;
}

int GetLiveAdjustCount(int handIdx) {
    if (handIdx < 0 || handIdx > 1) return 0;
    return g_hands[handIdx].liveAdjustCount;
}

void SyncScoreSubmission() {
    auto const& cfg = GetTweakConfig();
    bool mustDisable = false;
    if (g_inGameplay) {
        mustDisable = (cfg.enabled && cfg.liveAutoCal && g_allowLiveAutoCalMode && IsActiveSlotTrusted()) ||
                      g_usedLiveCalThisSession;
    } else {
        mustDisable = g_holdBlockUntilMenu;
    }
    bool wantEnabled = !mustDisable;
    int wantState = wantEnabled ? 1 : 0;

    // If user turned off enabled or liveAutoCal mid-song, immediately roll back any in-flight blend.
    if (!cfg.enabled || !cfg.liveAutoCal) {
        g_liveCalAllowedThisSession = false;
        RollbackLiveBlend(0);
        RollbackLiveBlend(1);
    }

    ResolveMetaCore();
    if (g_metaSetScoreSub == nullptr) {
        if (!wantEnabled) {
            PaperLogger.warn("MetaCore not found; score submission cannot be disabled for {} (liveAutoCal will remain blocked)",
                             kScoreSubTag);
        }
        return;
    }

    if (g_lastMetaSubEnabled == wantState) return;
    g_metaSetScoreSub(std::string(kScoreSubTag), wantEnabled);
    g_lastMetaSubEnabled = wantState;

    bool isDis = g_metaIsDisabled ? g_metaIsDisabled() : !wantEnabled;
    PaperLogger.info("MetaCore score submission {} for {} (IsScoreSubmissionDisabled={})",
                     wantEnabled ? "ENABLED" : "DISABLED", kScoreSubTag, isDis);
}

void OnReturnedToMenu() {
    if (g_inGameplay) return;
    if (g_holdBlockUntilMenu) {
        g_holdBlockUntilMenu = false;
        SyncScoreSubmission();
    }
}

void OnGameplayStart(bool allowLiveAutoCal) {
    g_inGameplay = true;
    g_allowLiveAutoCalMode = allowLiveAutoCal;
    g_holdBlockUntilMenu = false;
    g_usedLiveCalThisSession = false;
    g_disabledOnceThisSession = false;
    g_loggedFailClosedThisSession = false;

    SyncScoreSubmission();

    auto const& cfg = GetTweakConfig();
    g_liveCalAllowedThisSession = allowLiveAutoCal &&
                                  cfg.enabled &&
                                  cfg.liveAutoCal &&
                                  IsActiveSlotTrusted() &&
                                  EnsureScoreSubmissionBlockedForLiveCal();
    if (allowLiveAutoCal && cfg.enabled && cfg.liveAutoCal && !g_liveCalAllowedThisSession) {
        PaperLogger.warn("GameplayCalibrator: liveAutoCal suppressed for this run (score protection unverified or active slot untrusted)");
    }

    g_liveSongStartRot[0] = QNorm(cfg.left.rotation);
    g_liveSongStartRot[1] = QNorm(cfg.right.rotation);
    g_liveDirty = false;
    g_hands[0].ResetAll();
    g_hands[1].ResetAll();
}

void OnGameplayEnd() {
    auto& cfg = GetTweakConfig();

    for (int h = 0; h < 2; ++h) {
        auto& acc = g_hands[h];
        if (acc.liveBlendActive) {
            if (cfg.enabled && cfg.liveAutoCal && g_liveCalAllowedThisSession) {
                (void)CommitLiveBlend(h);
            } else {
                RollbackLiveBlend(h);
            }
        }
        acc.ResetDeriv();
    }

    if (g_liveDirty) {
        SyncEulerFromQuat(cfg.left);
        SyncEulerFromQuat(cfg.right);
        OffsetController::Refresh();
        if (SaveTweakConfig()) {
            g_liveDirty = false;
            PaperLogger.info(
                "LiveAutoTune saved: L(n={} euler=({:+.2f},{:+.2f},{:+.2f})) R(n={} euler=({:+.2f},{:+.2f},{:+.2f}))",
                g_hands[0].liveAdjustCount, cfg.left.rotationEuler.x, cfg.left.rotationEuler.y, cfg.left.rotationEuler.z,
                g_hands[1].liveAdjustCount, cfg.right.rotationEuler.x, cfg.right.rotationEuler.y, cfg.right.rotationEuler.z);
        } else {
            // SaveTweakConfig() armed disk retry backoff; keep g_liveDirty = true and report failure honestly.
            PaperLogger.error(
                "LiveAutoTune save FAILED (retry scheduled): L(n={}) R(n={})",
                g_hands[0].liveAdjustCount, g_hands[1].liveAdjustCount);
        }
    }

    bool const holdProtection = g_usedLiveCalThisSession ||
                                (g_allowLiveAutoCalMode && cfg.enabled && cfg.liveAutoCal && IsActiveSlotTrusted());

    g_inGameplay = false;
    g_allowLiveAutoCalMode = false;
    g_liveCalAllowedThisSession = false;
    g_usedLiveCalThisSession = false;
    g_disabledOnceThisSession = false;
    g_holdBlockUntilMenu = holdProtection;
    SyncScoreSubmission();
}

void OnGameplayInitAborted() {
    for (int h = 0; h < 2; ++h) {
        auto& acc = g_hands[h];
        if (acc.liveBlendActive) {
            RollbackLiveBlend(h);
        }
        acc.ResetDeriv();
    }
    g_liveDirty = false;
    g_inGameplay = false;
    g_allowLiveAutoCalMode = false;
    g_liveCalAllowedThisSession = false;
    g_usedLiveCalThisSession = false;
    g_disabledOnceThisSession = false;
    g_holdBlockUntilMenu = false;
    SyncScoreSubmission();
}

void OnTrackingLost(XRNode node) {
    int h = -1;
    if (node == XRNode::LeftHand) h = 0;
    else if (node == XRNode::RightHand) h = 1;
    else return;
    g_hands[h].ResetDeriv();
}

void OnControllerFrame(XRNode node, Vec3 rawWorldPos, Quat rawWorldRot,
                       Quat playspaceWorldRot, Vec3 hwAnchorLocalPos, float dt) {
    if (!g_inGameplay) return;

    int h = -1;
    if (node == XRNode::LeftHand) h = 0;
    else if (node == XRNode::RightHand) h = 1;
    else return;

    auto& cfg = GetTweakConfig();
    auto& acc = g_hands[h];

    // Always resolve an active blend first so disabling liveAutoCal mid-blend rolls back immediately.
    if (acc.liveBlendActive) {
        if (!cfg.enabled || !cfg.liveAutoCal || !g_liveCalAllowedThisSession ||
            !EnsureScoreSubmissionBlockedForLiveCal()) {
            g_liveCalAllowedThisSession = false;
            RollbackLiveBlend(h);
        } else if (std::isfinite(dt) && dt > 0.0f && dt < 0.1f) {
            auto& handCfg = (h == 0) ? cfg.left : cfg.right;
            acc.liveBlendElapsed += dt;
            float u = std::clamp(acc.liveBlendElapsed / kLiveBlendDurationSec, 0.0f, 1.0f);
            if (u >= 1.0f) {
                (void)CommitLiveBlend(h);
            } else {
                float s = u * u * (3.0f - 2.0f * u);
                handCfg.rotation = QSlerp(acc.liveBlendStartRot, acc.liveBlendTargetRot, s);
                OffsetController::Refresh();
            }
        }
    }

    // Zero per-frame overhead during normal gameplay when live auto-tune is off.
    if (!cfg.enabled || !cfg.liveAutoCal || !g_liveCalAllowedThisSession) {
        return;
    }

    if (!IsFiniteVec3(rawWorldPos) || !IsValidQuat(rawWorldRot) || !std::isfinite(dt)) {
        acc.ResetDeriv();
        return;
    }

    auto const& handCfg = (h == 0) ? cfg.left : cfg.right;

    if (!acc.hasNoteLaneRot) {
        acc.latestLaneWorldRot = IsValidQuat(playspaceWorldRot) ? QNorm(playspaceWorldRot) : Quat{0, 0, 0, 1};
    }

    // Update latest WORLD-space raw rotation, pivot, hilt (using actual hardware zero-offset anchor),
    // and saber orientation.
    Vec3 anchorLocal = IsFiniteVec3(hwAnchorLocalPos)
        ? hwAnchorLocalPos
        : Vec3{(h == 0) ? -0.005f : 0.005f, kMenuHandleOffY, kMenuHandleOffZ};
    Vec3 hiltLocalInSaber = Add(Scale(kSaberE3, handCfg.zOffset), anchorLocal);
    Vec3 hiltInCtrl = Add(handCfg.pivot, QRotate(handCfg.rotation, hiltLocalInSaber));
    acc.latestRawWorldRot = QNorm(rawWorldRot);
    acc.latestPivotWorld = Add(rawWorldPos, QRotate(acc.latestRawWorldRot, handCfg.pivot));
    acc.latestHiltWorld = Add(rawWorldPos, QRotate(acc.latestRawWorldRot, hiltInCtrl));
    Quat saberWorldRot = QNorm(QMul(acc.latestRawWorldRot, handCfg.rotation));
    acc.latestSaberWorldRot = saberWorldRot;
    acc.latestPoseTime = SteadyClock::now();
    acc.hasLatestPose = true;

    Quat laneRot = acc.latestLaneWorldRot;
    Quat invLaneRot = QInv(laneRot);
    Vec3 bladeWorld = Normalise(QRotate(saberWorldRot, kSaberE3));
    Vec3 bladeLane = Normalise(QRotate(invLaneRot, bladeWorld));

    if (!acc.hasPrev || dt < 0.002f || dt > 0.05f) {
        acc.prevSaberWorldRot = saberWorldRot;
        acc.hasPrev = true;
        return;
    }

    if (acc.activePlayTimerSec > 0.0f) {
        acc.activePlayTimerSec = std::max(0.0f, acc.activePlayTimerSec - dt);
    }

    if (acc.liveBlendActive) {
        acc.prevSaberWorldRot = saberWorldRot;
        return;
    }

    // Lane-space saber angular velocity for pure-vertical pitch-envelope fallback.
    Quat qWorldRel = QMul(saberWorldRot, QInv(acc.prevSaberWorldRot));
    Quat qLaneRel = QMul(QMul(invLaneRot, qWorldRel), laneRot);
    if (qLaneRel.w < 0.0f) {
        qLaneRel.x = -qLaneRel.x; qLaneRel.y = -qLaneRel.y;
        qLaneRel.z = -qLaneRel.z; qLaneRel.w = -qLaneRel.w;
    }
    float vLen = std::sqrt(qLaneRel.x * qLaneRel.x + qLaneRel.y * qLaneRel.y + qLaneRel.z * qLaneRel.z);
    float ang = 2.0f * std::atan2(vLen, std::clamp(qLaneRel.w, -1.0f, 1.0f));
    float wmag = ang / dt;
    float wxRatio = (vLen > 1e-7f) ? (std::fabs(qLaneRel.x) / vLen) : 0.0f;

    if (acc.activePlayTimerSec > 0.0f &&
        wmag > kMinPitchOmega &&
        vLen > 1e-7f &&
        bladeLane.z > kMinPitchBladeFwdZ &&
        wxRatio > kMinPitchVertOmegaRatio) {
        float pitchDeg = std::asin(std::clamp(bladeLane.y, -1.0f, 1.0f)) * kRadToDeg;
        int bin = static_cast<int>(std::floor(pitchDeg + 90.0f));
        bin = std::clamp(bin, 0, kPitchBins - 1);
        acc.livePitchHist[bin]++;
        acc.livePitchFrames++;

        if (std::fabs(pitchDeg) < 30.0f && bladeLane.z > kMinPitchAxisFwdZ) {
            Vec3 laneXWorld = QRotate(laneRot, Vec3{1.0f, 0.0f, 0.0f});
            Vec3 uX = QRotate(QInv(acc.latestRawWorldRot), laneXWorld);
            acc.livePitchAxisSum[0] += static_cast<double>(uX.x);
            acc.livePitchAxisSum[1] += static_cast<double>(uX.y);
            acc.livePitchAxisSum[2] += static_cast<double>(uX.z);
        }

        if (acc.livePitchFrames >= kLivePitchBatchFrames) {
            int songAxes = CountObservedAxes(acc.liveSongCut2D, kLiveMinEig);
            int liveAxes = CountObservedAxes(acc.liveCut2D, kLiveMinEig);
            bool pureVertMap = !acc.everObservedTwoAxes &&
                               (acc.livePitchCuts >= kLivePitchMinCuts) &&
                               (songAxes < 2 && liveAxes < 2) &&
                               (acc.livePitchNonVertCuts * 100 < acc.livePitchCuts * kMaxNonVertPctForPitchFallback);
            float rowSpan = acc.liveMaxNoteY - acc.liveMinNoteY;
            float meanRelY = (acc.livePitchCuts > 0)
                ? static_cast<float>(acc.liveSumNoteRelY / static_cast<double>(acc.livePitchCuts))
                : 999.0f;
            bool heightBalanced = pureVertMap &&
                                  (rowSpan >= kMinNoteRowSpanM) &&
                                  (std::fabs(meanRelY) <= kMaxLiveNoteRelYBiasM);

            if (heightBalanced) {
                float p5 = HistogramPercentile(acc.livePitchHist, acc.livePitchFrames, 0.05f);
                float p95 = HistogramPercentile(acc.livePitchHist, acc.livePitchFrames, 0.95f);
                float pitMid = 0.5f * (p5 + p95);

                double xLen = std::sqrt(acc.livePitchAxisSum[0] * acc.livePitchAxisSum[0] +
                                        acc.livePitchAxisSum[1] * acc.livePitchAxisSum[1] +
                                        acc.livePitchAxisSum[2] * acc.livePitchAxisSum[2]);
                if (std::fabs(pitMid) >= kLivePitchDeadbandDeg && xLen > 1e-6) {
                    float remCap = kMaxLivePitchFallbackDeg - std::fabs(acc.livePitchFallbackAppliedDeg);
                    float rawUp = std::clamp(-pitMid * kLivePitchGain, -kMaxLivePitchStepDeg, kMaxLivePitchStepDeg);
                    float nextTotal = std::clamp(acc.livePitchFallbackAppliedDeg + rawUp,
                                                 -kMaxLivePitchFallbackDeg, kMaxLivePitchFallbackDeg);
                    float pitUp = nextTotal - acc.livePitchFallbackAppliedDeg;
                    if (std::fabs(pitUp) >= 0.25f && (remCap > 0.0f || pitUp * acc.livePitchFallbackAppliedDeg < 0.0f)) {
                        Vec3 axisX{
                            static_cast<float>(acc.livePitchAxisSum[0] / xLen),
                            static_cast<float>(acc.livePitchAxisSum[1] / xLen),
                            static_cast<float>(acc.livePitchAxisSum[2] / xLen),
                        };
                        int const snapCuts = acc.livePitchCuts;
                        int const snapNonVert = acc.livePitchNonVertCuts;
                        int const nextAdjNum = acc.liveAdjustCount + 1;
                        Quat qPit = AngleAxisRad(axisX, -pitUp * kDegToRad);
                        if (QueueLiveRotation(h, qPit, /*localRightMul=*/false,
                                              /*isPitchFallback=*/true, nextTotal)) {
                            PaperLogger.info(
                                "LiveAutoTune PitchFallback ({}): pitMid={:+.1f}deg (cuts={} nonV={} span={:.2f}m relY={:+.2f}m) -> pitUp={:+.2f}deg (targetCum={:+.1f} adj#{})",
                                h == 0 ? "L" : "R", pitMid, snapCuts, snapNonVert,
                                rowSpan, meanRelY, pitUp, nextTotal, nextAdjNum);
                        }
                    }
                }
                acc.ResetLivePitchWindow();
            } else if (!pureVertMap && acc.livePitchCuts >= kLivePitchMinCuts) {
                acc.ResetLivePitchWindow();
            } else if (acc.livePitchFrames >= kLivePitchMaxWindowFrames) {
                acc.ResetLivePitchWindow();
            }
        }
    }

    acc.prevSaberWorldRot = saberWorldRot;
}

void OnNoteCut(bool isLeft,
               float timeDeviationSec,
               float cutDistanceToCenter,
               Vec3 cutPointWorld,
               Vec3 cutNormalWorld,
               Vec3 notePosWorld,
               Quat worldRotation,
               Quat inverseWorldRotation) {
    auto const& cfg = GetTweakConfig();
    if (!g_inGameplay || !g_liveCalAllowedThisSession || !cfg.enabled || !cfg.liveAutoCal) {
        return;
    }
    if (!std::isfinite(timeDeviationSec) || std::fabs(timeDeviationSec) > 0.25f) return;
    if (!std::isfinite(cutDistanceToCenter)) return;
    if (!IsFiniteVec3(cutPointWorld) || !IsFiniteVec3(cutNormalWorld) ||
        !IsFiniteVec3(notePosWorld) || !IsValidQuat(inverseWorldRotation)) {
        return;
    }

    int h = isLeft ? 0 : 1;
    auto& acc = g_hands[h];

    acc.latestLaneWorldRot = IsValidQuat(worldRotation)
        ? QNorm(worldRotation)
        : QNorm(QInv(inverseWorldRotation));
    acc.hasNoteLaneRot = true;

    bool freshPose = acc.hasLatestPose;
    if (freshPose) {
        float poseAgeSec = std::chrono::duration<float>(SteadyClock::now() - acc.latestPoseTime).count();
        if (poseAgeSec < 0.0f || poseAgeSec > kMaxPoseAgeSec) {
            freshPose = false;
        }
    }
    if (!freshPose || acc.liveBlendActive) {
        return;
    }

    Vec3 nUnit = Normalise(cutNormalWorld);
    if (Len(nUnit) < 0.5f) return;

    Vec3 cutNormalLane = QRotate(inverseWorldRotation, nUnit);
    if (!IsFiniteVec3(cutNormalLane)) {
        return;
    }

    float dSigned = Dot(Sub(cutPointWorld, notePosWorld), nUnit);
    if (!std::isfinite(dSigned) || std::fabs(dSigned) > 0.35f) {
        return;
    }

    Vec3 rWorld = Sub(cutPointWorld, acc.latestPivotWorld);
    float reach = Len(rWorld);
    if (!std::isfinite(reach) || reach < 0.55f || reach > 1.35f) {
        return;
    }

    // Exact rigid-body Jacobian in saber-local frame: J_i = n_local . (e_i x r_local)
    Quat invSaberWorld = QInv(acc.latestSaberWorldRot);
    Vec3 nLoc = QRotate(invSaberWorld, nUnit);
    Vec3 rLoc = QRotate(invSaberWorld, rWorld);
    float j0 = Dot(nLoc, Cross(kSaberE1, rLoc));
    float j1 = Dot(nLoc, Cross(kSaberE2, rLoc));
    if (!std::isfinite(j0) || !std::isfinite(j1)) {
        return;
    }

    acc.activePlayTimerSec = kActivePlayWindowSec;

    int cat = 2;
    if (std::fabs(cutNormalLane.x) > kCardinalNormalThresh) cat = 0;       // Vertical
    else if (std::fabs(cutNormalLane.y) > kCardinalNormalThresh) cat = 1;  // Horizontal

    if (std::isfinite(notePosWorld.y) && std::isfinite(acc.latestHiltWorld.y)) {
        float ny = notePosWorld.y;
        float relY = ny - acc.latestHiltWorld.y;
        acc.liveMinNoteY = std::min(acc.liveMinNoteY, ny);
        acc.liveMaxNoteY = std::max(acc.liveMaxNoteY, ny);
        acc.liveSumNoteRelY += static_cast<double>(relY);
        acc.livePitchCuts++;
        if (cat != 0) acc.livePitchNonVertCuts++;
    }

    acc.liveSongCut2D.Add(dSigned, j0, j1, cat);
    acc.liveCut2D.Add(dSigned, j0, j1, cat);
    if (!acc.everObservedTwoAxes &&
        (CountObservedAxes(acc.liveSongCut2D, kLiveMinEig) >= 2 ||
         CountObservedAxes(acc.liveCut2D, kLiveMinEig) >= 2)) {
        acc.everObservedTwoAxes = true;
    }

    if (acc.liveCut2D.count >= kLiveCutBatch) {
        auto res = SolveTangent2D(acc.liveCut2D,
                                  kLiveCutBatch,
                                  kLiveLambdaReg,
                                  kLiveMinEig,
                                  kLiveSnrThresh,
                                  kLiveDeadbandM,
                                  kLiveCutGain,
                                  kMaxLiveCutStepDeg);
        int nBatch = acc.liveCut2D.count;
        int nV = acc.liveCut2D.vertCount;
        int nH = acc.liveCut2D.horizCount;
        int nD = acc.liveCut2D.diagCount;
        int nextAdjNum = acc.liveAdjustCount + 1;
        if (res.valid && res.totalDeg >= 0.25f) {
            Quat qLocal = LocalTangentToQuat(res.theta1Rad, res.theta2Rad);
            if (QueueLiveRotation(h, qLocal, /*localRightMul=*/true)) {
                PaperLogger.info(
                    "LiveAutoTune 2D ({}): n={} (V={} H={} D={}) ev=[{:.1f},{:.1f}] z=[{:.1f},{:.1f}] eff=[{:.1f},{:.1f}]cm -> dRot={:.2f}deg (e1={:+.2f},e2={:+.2f}) (queued adj#{})",
                    isLeft ? "L" : "R", nBatch, nV, nH, nD,
                    res.ev1, res.ev2, res.z1, res.z2, res.eff1Cm, res.eff2Cm,
                    res.totalDeg, res.theta1Rad * kRadToDeg, res.theta2Rad * kRadToDeg,
                    nextAdjNum);
            } else {
                acc.liveCut2D.Reset();
            }
        } else {
            acc.liveCut2D.Reset();
        }
    }
}

}  // namespace GameplayCalibrator
