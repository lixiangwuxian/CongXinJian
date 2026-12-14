#pragma once

#include "UnityEngine/Quaternion.hpp"
#include "UnityEngine/Vector3.hpp"

// Port of Easy Offset's RotationPointTracker with translation-drift and
// matrix-conditioning guards.
class RotationPointTracker {
public:
    void Reset();

    // Feed a new controller pose and frame delta time (seconds). Call once per frame.
    void Update(UnityEngine::Vector3 pos, UnityEngine::Quaternion rot, float dt = 0.011f);

    // True once enough well-conditioned rotation samples have been accumulated.
    bool HasResult() const { return hasResult_; }

    // The estimated local-space pivot point.
    UnityEngine::Vector3 GetLocalOrigin() const { return localOrigin_; }

private:
    float ata_[3][3]{};
    float atb_[3]{};

    float totalWeight_ = 0.0f;
    float accumDt_ = 0.0f;
    bool hasPrev_ = false;
    bool hasResult_ = false;

    UnityEngine::Vector3 prevPos_{0, 0, 0};
    UnityEngine::Quaternion prevRot_{0, 0, 0, 1};
    UnityEngine::Vector3 localOrigin_{0, 0, 0};

    static constexpr float kMinAngleDeg = 2.0f;      // ignore tiny rotations
    static constexpr float kMaxAngleDeg = 45.0f;     // reject tracking glitch jumps
    static constexpr float kMaxAccumTimeSec = 0.35f; // re-anchor if rotating too slowly
    static constexpr float kMaxDriftChordM = 0.08f;  // re-anchor on pure translation drift
    static constexpr float kMaxSampleRadiusM = 0.40f;// reject non-physical lever arms
    static constexpr float kMaxPivotDistM = 0.25f;   // physical wrist pivot distance limit
    static constexpr float kMinCondRatio = 0.05f;    // require multi-axis conditioning
    static constexpr int kMinSamples = 10;

    int sampleCount_ = 0;

    void AccumulateLine(UnityEngine::Vector3 localPoint,
                        UnityEngine::Vector3 localDir, float weight);
    bool Solve();
};
