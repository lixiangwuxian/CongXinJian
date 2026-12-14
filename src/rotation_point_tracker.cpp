#include "rotation_point_tracker.hpp"

#include <cmath>
#include <cstring>

using Vec3 = UnityEngine::Vector3;
using Quat = UnityEngine::Quaternion;

namespace {

Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x};
}

float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

float Len(Vec3 v) { return std::sqrt(Dot(v, v)); }

Vec3 Normalise(Vec3 v) {
    float l = Len(v);
    return l > 1e-6f ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0, 0, 0};
}

Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Scale(Vec3 v, float s) { return {v.x * s, v.y * s, v.z * s}; }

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

void ToAngleAxis(Quat q, float& angle, Vec3& axis) {
    if (q.w < 0.0f) { q.x = -q.x; q.y = -q.y; q.z = -q.z; q.w = -q.w; }

    float sinHalfSq = q.x * q.x + q.y * q.y + q.z * q.z;
    if (sinHalfSq < 1e-10f) {
        angle = 0.0f;
        axis = {0, 1, 0};
        return;
    }
    float sinHalf = std::sqrt(sinHalfSq);
    angle = 2.0f * std::atan2(sinHalf, q.w);
    float invSin = 1.0f / sinHalf;
    axis = {q.x * invSin, q.y * invSin, q.z * invSin};
}

}  // namespace

void RotationPointTracker::Reset() {
    std::memset(ata_, 0, sizeof(ata_));
    std::memset(atb_, 0, sizeof(atb_));
    totalWeight_ = 0.0f;
    accumDt_ = 0.0f;
    hasPrev_ = false;
    hasResult_ = false;
    sampleCount_ = 0;
    localOrigin_ = {0, 0, 0};
}

void RotationPointTracker::Update(Vec3 pos, Quat rot, float dt) {
    if (!hasPrev_) {
        prevPos_ = pos;
        prevRot_ = rot;
        accumDt_ = 0.0f;
        hasPrev_ = true;
        return;
    }

    if (std::isfinite(dt) && dt > 0.0f && dt < 0.5f) {
        accumDt_ += dt;
    }

    Quat deltaRot = QMul(rot, QInv(prevRot_));

    float angle;
    Vec3 worldAxis;
    ToAngleAxis(deltaRot, angle, worldAxis);

    float angleDeg = angle * (180.0f / 3.14159265f);
    Vec3 chord = Sub(pos, prevPos_);
    float chordLen = Len(chord);

    if (angleDeg < kMinAngleDeg) {
        // Re-anchor if the user translated significantly or waited too long without
        // rotating, preventing pure translation drift from inflating t = chord/(2*tan(a/2)).
        if (accumDt_ > kMaxAccumTimeSec || chordLen > kMaxDriftChordM) {
            prevPos_ = pos;
            prevRot_ = rot;
            accumDt_ = 0.0f;
        }
        return;
    }

    if (angleDeg > kMaxAngleDeg) {
        prevPos_ = pos;
        prevRot_ = rot;
        accumDt_ = 0.0f;
        return;
    }

    float axial = Dot(chord, worldAxis);
    Vec3 chordPerp = Sub(chord, Scale(worldAxis, axial));
    float perpLen = Len(chordPerp);
    if (perpLen < 1e-6f) {
        prevPos_ = pos;
        prevRot_ = rot;
        accumDt_ = 0.0f;
        return;
    }

    float halfAngle = angle * 0.5f;
    float tanHalf = std::tan(halfAngle);
    if (std::fabs(tanHalf) < 1e-6f) {
        prevPos_ = pos;
        prevRot_ = rot;
        accumDt_ = 0.0f;
        return;
    }

    float t = (perpLen * 0.5f) / tanHalf;
    // Reject non-physical instantaneous rotation centers (e.g. translation contamination).
    if (!std::isfinite(t) || t > kMaxSampleRadiusM) {
        prevPos_ = pos;
        prevRot_ = rot;
        accumDt_ = 0.0f;
        return;
    }

    Vec3 midpoint = Scale(Add(prevPos_, pos), 0.5f);
    Vec3 perpDir = Normalise(Cross(worldAxis, chordPerp));
    Vec3 worldCenter = Add(midpoint, Scale(perpDir, t));

    Quat invRot = QInv(rot);
    Vec3 localPoint = QRotate(invRot, Sub(worldCenter, pos));
    Vec3 localDir = Normalise(QRotate(invRot, worldAxis));

    if (!std::isfinite(localPoint.x) || !std::isfinite(localPoint.y) || !std::isfinite(localPoint.z) ||
        Len(localPoint) > kMaxSampleRadiusM + 0.05f) {
        prevPos_ = pos;
        prevRot_ = rot;
        accumDt_ = 0.0f;
        return;
    }

    float weight = angleDeg;
    AccumulateLine(localPoint, localDir, weight);
    sampleCount_++;

    if (sampleCount_ >= kMinSamples) {
        hasResult_ = Solve();
    }

    prevPos_ = pos;
    prevRot_ = rot;
    accumDt_ = 0.0f;
}

void RotationPointTracker::AccumulateLine(Vec3 p, Vec3 d, float weight) {
    float M[3][3];
    float dv[3] = {d.x, d.y, d.z};
    float pv[3] = {p.x, p.y, p.z};

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            M[i][j] = ((i == j) ? 1.0f : 0.0f) - dv[i] * dv[j];
        }
    }

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            ata_[i][j] += weight * M[i][j];
        }
        float mp = 0.0f;
        for (int k = 0; k < 3; k++) mp += M[i][k] * pv[k];
        atb_[i] += weight * mp;
    }

    totalWeight_ += weight;
}

bool RotationPointTracker::Solve() {
    if (totalWeight_ < 1e-6f) return false;

    // True rotation-invariant spectral conditioning check on symmetric PSD matrix ata_
    // via 3x3 cyclic Jacobi eigenvalues: require minEig / maxEig >= kMinCondRatio.
    float sym[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            sym[i][j] = 0.5f * (ata_[i][j] + ata_[j][i]);
        }
    }
    for (int sweep = 0; sweep < 20; ++sweep) {
        float off = std::fabs(sym[0][1]) + std::fabs(sym[0][2]) + std::fabs(sym[1][2]);
        if (off < 1e-9f) break;
        for (int p = 0; p < 2; ++p) {
            for (int q = p + 1; q < 3; ++q) {
                float apq = sym[p][q];
                if (std::fabs(apq) < 1e-12f) continue;
                float app = sym[p][p];
                float aqq = sym[q][q];
                float tau = (aqq - app) / (2.0f * apq);
                float t = (tau >= 0.0f)
                              ? (1.0f / (tau + std::sqrt(1.0f + tau * tau)))
                              : (-1.0f / (-tau + std::sqrt(1.0f + tau * tau)));
                float c = 1.0f / std::sqrt(1.0f + t * t);
                float s = t * c;
                sym[p][p] = app - t * apq;
                sym[q][q] = aqq + t * apq;
                sym[p][q] = sym[q][p] = 0.0f;
                int r = 3 - p - q;
                float arp = sym[r][p];
                float arq = sym[r][q];
                sym[r][p] = sym[p][r] = c * arp - s * arq;
                sym[r][q] = sym[q][r] = s * arp + c * arq;
            }
        }
    }
    float e0 = sym[0][0], e1 = sym[1][1], e2 = sym[2][2];
    float minEig = e0 < e1 ? (e0 < e2 ? e0 : e2) : (e1 < e2 ? e1 : e2);
    float maxEig = e0 > e1 ? (e0 > e2 ? e0 : e2) : (e1 > e2 ? e1 : e2);
    if (!std::isfinite(minEig) || !std::isfinite(maxEig) || maxEig < 1e-8f ||
        minEig <= 0.0f || (minEig / maxEig) < kMinCondRatio) {
        return false;
    }

    float a[3][4];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) a[i][j] = ata_[i][j];
        a[i][3] = atb_[i];
    }

    for (int col = 0; col < 3; col++) {
        int maxRow = col;
        float maxVal = std::fabs(a[col][col]);
        for (int row = col + 1; row < 3; row++) {
            float v = std::fabs(a[row][col]);
            if (v > maxVal) { maxVal = v; maxRow = row; }
        }
        if (maxVal < 1e-8f) return false;

        if (maxRow != col) {
            for (int j = 0; j < 4; j++) {
                float tmp = a[col][j];
                a[col][j] = a[maxRow][j];
                a[maxRow][j] = tmp;
            }
        }

        for (int row = col + 1; row < 3; row++) {
            float factor = a[row][col] / a[col][col];
            for (int j = col; j < 4; j++) {
                a[row][j] -= factor * a[col][j];
            }
        }
    }

    float x[3];
    for (int i = 2; i >= 0; i--) {
        x[i] = a[i][3];
        for (int j = i + 1; j < 3; j++) {
            x[i] -= a[i][j] * x[j];
        }
        x[i] /= a[i][i];
    }

    if (!std::isfinite(x[0]) || !std::isfinite(x[1]) || !std::isfinite(x[2])) {
        return false;
    }

    Vec3 candidate{x[0], x[1], x[2]};
    if (Len(candidate) > kMaxPivotDistM) {
        return false;
    }

    localOrigin_ = candidate;
    return true;
}
