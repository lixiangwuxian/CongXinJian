#include "swing_analyzer.hpp"

#include "config.hpp"

#include <algorithm>
#include <cmath>

namespace {

using Vec3 = UnityEngine::Vector3;
using Quat = UnityEngine::Quaternion;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kDegToRad = kPi / 180.0f;

Vec3 Add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Scale(Vec3 v, float s) { return {v.x * s, v.y * s, v.z * s}; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float Len(Vec3 v) { return std::sqrt(Dot(v, v)); }

Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x};
}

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
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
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

// Compute the eigenvector corresponding to the smallest eigenvalue of a 3x3
// symmetric matrix `a` via cyclic Jacobi rotations.
Vec3 SmallestEigenvector3x3(float a[3][3]) {
    float v[3][3] = {
        {1.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 1.0f},
    };

    for (int sweep = 0; sweep < 25; ++sweep) {
        float off = std::fabs(a[0][1]) + std::fabs(a[0][2]) + std::fabs(a[1][2]);
        if (off < 1e-10f) break;

        for (int p = 0; p < 2; ++p) {
            for (int q = p + 1; q < 3; ++q) {
                float apq = a[p][q];
                if (std::fabs(apq) < 1e-12f) continue;

                float app = a[p][p];
                float aqq = a[q][q];
                float tau = (aqq - app) / (2.0f * apq);
                float t = (tau >= 0.0f)
                              ? (1.0f / (tau + std::sqrt(1.0f + tau * tau)))
                              : (-1.0f / (-tau + std::sqrt(1.0f + tau * tau)));
                float c = 1.0f / std::sqrt(1.0f + t * t);
                float s = t * c;

                a[p][p] = app - t * apq;
                a[q][q] = aqq + t * apq;
                a[p][q] = 0.0f;
                a[q][p] = 0.0f;

                int r = 3 - p - q;
                float arp = a[r][p];
                float arq = a[r][q];
                a[r][p] = a[p][r] = c * arp - s * arq;
                a[r][q] = a[q][r] = s * arp + c * arq;

                for (int i = 0; i < 3; ++i) {
                    float vip = v[i][p];
                    float viq = v[i][q];
                    v[i][p] = c * vip - s * viq;
                    v[i][q] = s * vip + c * viq;
                }
            }
        }
    }

    int minCol = 0;
    if (a[1][1] < a[minCol][minCol]) minCol = 1;
    if (a[2][2] < a[minCol][minCol]) minCol = 2;

    return Normalise({v[0][minCol], v[1][minCol], v[2][minCol]});
}

}  // namespace

void SwingAnalyzer::Reset() {
    head_ = 0;
    count_ = 0;
    for (int i = 0; i < kMaxCapacity; ++i) {
        localNormals_[i] = {0, 0, 0};
        normalWeights_[i] = 0.0f;
    }
    hasPrevTip_ = false;
    prevTip_ = {0, 0, 0};
    lastLocalNormal_ = {0, 0, 0};
    hasLocalNormal_ = false;
    rawCurveDeg_ = 0.0f;
    tipDeviation_ = 0.0f;
    fullSwingAngleDeg_ = 0.0f;
    bladeRotSpanDeg_ = 0.0f;
    lastPlaneNormal_ = {-1, 0, 0};
}

void SwingAnalyzer::Update(Vec3 rawWorldPos, Quat rawWorldRot, Vec3 pivotLocal,
                           float zOffset, Quat saberRot, float dt) {
    const Vec3 kSaberFwd{kSaberFwdX, kSaberFwdY, kSaberFwdZ};

    Vec3 bladeOff = Scale(kSaberFwd, zOffset);
    Vec3 translation = Add(pivotLocal, QRotate(saberRot, bladeOff));
    Vec3 pivotWorld = Add(rawWorldPos, QRotate(rawWorldRot, translation));
    Quat saberWorldRot = QMul(rawWorldRot, saberRot);
    Vec3 bladeDir = Normalise(QRotate(saberWorldRot, kSaberFwd));
    Vec3 tipWorld = Add(pivotWorld, bladeDir);

    int const slot = head_;
    tipPos_[slot] = tipWorld;
    pivotPos_[slot] = pivotWorld;
    bladeDir_[slot] = bladeDir;
    localNormals_[slot] = {0, 0, 0};
    normalWeights_[slot] = 0.0f;
    head_ = (head_ + 1) % kMaxCapacity;
    if (count_ < kMaxCapacity) count_++;

    if (count_ >= kMinSamples) {
        Vec3 avgTip{0, 0, 0};
        Vec3 avgPivot{0, 0, 0};
        Vec3 avgBlade{0, 0, 0};
        for (int i = 0; i < count_; ++i) {
            avgTip = Add(avgTip, tipPos_[i]);
            avgPivot = Add(avgPivot, pivotPos_[i]);
            avgBlade = Add(avgBlade, bladeDir_[i]);
        }
        float invN = 1.0f / static_cast<float>(count_);
        avgTip = Scale(avgTip, invN);
        avgPivot = Scale(avgPivot, invN);
        avgBlade = Normalise(avgBlade);

        float cov[3][3] = {};
        for (int i = 0; i < count_; ++i) {
            Vec3 d = Sub(tipPos_[i], avgTip);
            cov[0][0] += d.x * d.x;
            cov[0][1] += d.x * d.y;
            cov[0][2] += d.x * d.z;
            cov[1][1] += d.y * d.y;
            cov[1][2] += d.y * d.z;
            cov[2][2] += d.z * d.z;
        }
        cov[1][0] = cov[0][1];
        cov[2][0] = cov[0][2];
        cov[2][1] = cov[1][2];

        Vec3 planeNormal = SmallestEigenvector3x3(cov);

        Vec3 refLeft = Cross(avgBlade, {0.0f, 1.0f, 0.0f});
        if (Len(refLeft) < 1e-4f) {
            refLeft = {-1.0f, 0.0f, 0.0f};
        } else {
            refLeft = Normalise(refLeft);
        }
        if (Dot(planeNormal, refLeft) < 0.0f) {
            planeNormal = Scale(planeNormal, -1.0f);
        }
        lastPlaneNormal_ = planeNormal;

        float sumDistSq = 0.0f;
        for (int i = 0; i < count_; ++i) {
            float dist = Dot(Sub(tipPos_[i], avgTip), planeNormal);
            sumDistSq += dist * dist;
        }
        tipDeviation_ = std::sqrt(sumDistSq * invN);

        float pivotHeight = Dot(Sub(avgPivot, avgTip), planeNormal);
        float clampedH = std::clamp(pivotHeight, -0.999f, 0.999f);
        rawCurveDeg_ = std::asin(clampedH) * kRadToDeg;

        Vec3 planeOrigin = Sub(avgPivot, Scale(planeNormal, pivotHeight));
        Vec3 basisU = Sub(avgBlade, Scale(planeNormal, Dot(avgBlade, planeNormal)));
        if (Len(basisU) < 1e-4f) {
            basisU = Sub(avgTip, planeOrigin);
        }
        basisU = Normalise(basisU);
        Vec3 basisV = Normalise(Cross(planeNormal, basisU));

        float minAng = 1e9f;
        float maxAng = -1e9f;
        float minBladeAng = 1e9f;
        float maxBladeAng = -1e9f;
        for (int i = 0; i < count_; ++i) {
            Vec3 r = Sub(tipPos_[i], planeOrigin);
            float u = Dot(r, basisU);
            float v = Dot(r, basisV);
            if (u * u + v * v >= 1e-6f) {
                float ang = std::atan2(v, u);
                if (ang < minAng) minAng = ang;
                if (ang > maxAng) maxAng = ang;
            }
            // True blade-direction angular span in the swing plane (immune to pure translation).
            float bu = Dot(bladeDir_[i], basisU);
            float bv = Dot(bladeDir_[i], basisV);
            if (bu * bu + bv * bv >= 0.04f) {
                float bang = std::atan2(bv, bu);
                if (bang < minBladeAng) minBladeAng = bang;
                if (bang > maxBladeAng) maxBladeAng = bang;
            }
        }
        fullSwingAngleDeg_ = (maxAng > minAng) ? ((maxAng - minAng) * kRadToDeg) : 0.0f;
        bladeRotSpanDeg_ = (maxBladeAng > minBladeAng) ? ((maxBladeAng - minBladeAng) * kRadToDeg) : 0.0f;

        if (hasPrevTip_ && dt > 1e-5f) {
            float tipVel = Len(Sub(tipWorld, prevTip_)) / dt;
            tipVel = std::min(tipVel, 30.0f);
            float ratio = static_cast<float>(count_) / static_cast<float>(kMaxCapacity);
            float weight = std::sqrt(ratio) * tipVel * tipVel;

            if (weight > 1e-4f) {
                Vec3 localNormal = Normalise(QRotate(QInv(rawWorldRot), planeNormal));
                if (hasLocalNormal_ && Dot(localNormal, lastLocalNormal_) < 0.0f) {
                    localNormal = Scale(localNormal, -1.0f);
                }
                lastLocalNormal_ = localNormal;
                hasLocalNormal_ = true;

                localNormals_[slot] = localNormal;
                normalWeights_[slot] = weight;
            }
        }
    }

    prevTip_ = tipWorld;
    hasPrevTip_ = true;
}

Vec3 SwingAnalyzer::ComputeUnnormalizedAverageLocalNormal(float& outConsistency,
                                                          int& outValidCount) const {
    outConsistency = 0.0f;
    outValidCount = 0;
    if (count_ == 0) return {0, 0, 0};

    Vec3 accum{0, 0, 0};
    float totalW = 0.0f;
    for (int i = 0; i < count_; ++i) {
        if (normalWeights_[i] <= 0.0f) continue;
        accum = Add(accum, Scale(localNormals_[i], normalWeights_[i]));
        totalW += normalWeights_[i];
        ++outValidCount;
    }
    if (totalW < 1e-6f || outValidCount == 0) return {0, 0, 0};
    Vec3 mean = Scale(accum, 1.0f / totalW);
    outConsistency = Len(mean);  // 1.0 = perfectly consistent unit normals, <0.65 = scattered
    return mean;
}

bool SwingAnalyzer::HasValidSwing() const {
    if (count_ < kMinSamples) return false;
    if (fullSwingAngleDeg_ < kMinSwingAngleDeg) return false;
    if (bladeRotSpanDeg_ < kMinBladeRotSpanDeg) return false;
    if (!std::isfinite(tipDeviation_) || tipDeviation_ > kMaxTipDeviationM) return false;

    float consistency = 0.0f;
    int validNormals = 0;
    (void)ComputeUnnormalizedAverageLocalNormal(consistency, validNormals);
    return validNormals >= 10 && consistency >= kMinNormalConsistency;
}

float SwingAnalyzer::GetSwingCurveDeg(bool isLeft) const {
    return isLeft ? -rawCurveDeg_ : rawCurveDeg_;
}

Vec3 SwingAnalyzer::GetAverageLocalNormal() const {
    float consistency = 0.0f;
    int validNormals = 0;
    Vec3 mean = ComputeUnnormalizedAverageLocalNormal(consistency, validNormals);
    if (validNormals == 0 || consistency < 1e-6f) return {0, 0, 0};
    return Scale(mean, 1.0f / consistency);
}

Quat SwingAnalyzer::ComputeFixedRotation(Quat currentSaberRot, bool& ok) const {
    ok = false;
    if (!HasValidSwing()) return currentSaberRot;

    float consistency = 0.0f;
    int validNormals = 0;
    Vec3 mean = ComputeUnnormalizedAverageLocalNormal(consistency, validNormals);
    if (validNormals < 10 || consistency < kMinNormalConsistency) return currentSaberRot;
    Vec3 n = Scale(mean, 1.0f / consistency);

    const Vec3 kSaberFwd{kSaberFwdX, kSaberFwdY, kSaberFwdZ};
    Vec3 curDir = Normalise(QRotate(currentSaberRot, kSaberFwd));

    Vec3 projected = Sub(curDir, Scale(n, Dot(curDir, n)));
    float projLen = Len(projected);
    if (projLen < 0.2f) return currentSaberRot;

    Vec3 targetDir = Scale(projected, 1.0f / projLen);
    float dot = std::clamp(Dot(curDir, targetDir), -1.0f, 1.0f);
    float corrAngleDeg = std::acos(dot) * kRadToDeg;
    if (!std::isfinite(corrAngleDeg) ||
        corrAngleDeg < kMinActionableCorrectionDeg ||
        corrAngleDeg > kRejectCorrectionDeg) {
        return currentSaberRot;
    }

    Vec3 rotAxis = Normalise(Cross(curDir, targetDir));
    if (Len(rotAxis) < 0.5f) return currentSaberRot;
    float clampedDeg = std::min(corrAngleDeg, kMaxCorrectionDeg);
    Quat align = AngleAxisRad(rotAxis, clampedDeg * kDegToRad);

    Quat fixed = QNorm(QMul(align, currentSaberRot));
    if (!std::isfinite(fixed.x) || !std::isfinite(fixed.y) ||
        !std::isfinite(fixed.z) || !std::isfinite(fixed.w)) {
        return currentSaberRot;
    }

    ok = true;
    return fixed;
}
