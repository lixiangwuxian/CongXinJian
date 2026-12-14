#pragma once

#include "UnityEngine/Quaternion.hpp"
#include "UnityEngine/Vector3.hpp"

// Port of Easy Offset's SwingAnalyzer + SwingBenchmark rotation fix.
class SwingAnalyzer {
public:
    void Reset();

    // Feed raw WORLD controller pose and current hand offset config each frame.
    // dt is frame delta time in seconds.
    void Update(UnityEngine::Vector3 rawWorldPos,
                UnityEngine::Quaternion rawWorldRot,
                UnityEngine::Vector3 pivotLocal,
                float zOffset,
                UnityEngine::Quaternion saberRot,
                float dt);

    // True once enough frames have been recorded, true blade direction swept a
    // wide rotational arc, tip path is planar, and local plane normals agree.
    bool HasValidSwing() const;

    int GetSampleCount() const { return count_; }

    // Measured swing curve in degrees (+ = outward curve, - = inward curve).
    float GetSwingCurveDeg(bool isLeft) const;

    // RMS tip deviation from the best-fit swing plane, in meters.
    float GetTipDeviationMeters() const { return tipDeviation_; }

    // Total angular span of the recorded swing in the fitted plane, in degrees.
    float GetFullSwingAngleDeg() const { return fullSwingAngleDeg_; }

    // Velocity-weighted average swing-plane normal in raw controller local space.
    UnityEngine::Vector3 GetAverageLocalNormal() const;

    // Computes a new saber local rotation that aligns the saber forward vector
    // into the measured swing plane (flattening inward/outward curve to ~0°).
    // Leaves pitch/balance intact and does not touch pivot.
    UnityEngine::Quaternion ComputeFixedRotation(
        UnityEngine::Quaternion currentSaberRot, bool& ok) const;

private:
    static constexpr int kMaxCapacity = 300;
    static constexpr int kMinSamples = 30;
    static constexpr float kMinSwingAngleDeg = 110.0f;
    static constexpr float kMinBladeRotSpanDeg = 80.0f;
    static constexpr float kMaxTipDeviationM = 0.15f;
    static constexpr float kMinNormalConsistency = 0.65f;
    static constexpr float kMinActionableCorrectionDeg = 0.25f;
    static constexpr float kMaxCorrectionDeg = 35.0f;
    static constexpr float kRejectCorrectionDeg = 45.0f;

    // Unified per-frame ring buffer so trajectory metrics and weighted plane normals
    // always correspond to the exact same active sample window.
    UnityEngine::Vector3 tipPos_[kMaxCapacity]{};
    UnityEngine::Vector3 pivotPos_[kMaxCapacity]{};
    UnityEngine::Vector3 bladeDir_[kMaxCapacity]{};
    UnityEngine::Vector3 localNormals_[kMaxCapacity]{};
    float normalWeights_[kMaxCapacity]{};

    int head_ = 0;
    int count_ = 0;

    bool hasPrevTip_ = false;
    UnityEngine::Vector3 prevTip_{0, 0, 0};
    UnityEngine::Vector3 lastLocalNormal_{0, 0, 0};
    bool hasLocalNormal_ = false;

    float rawCurveDeg_ = 0.0f;  // Right-hand outward-positive
    float tipDeviation_ = 0.0f;
    float fullSwingAngleDeg_ = 0.0f;
    float bladeRotSpanDeg_ = 0.0f;
    UnityEngine::Vector3 lastPlaneNormal_{-1, 0, 0};

    UnityEngine::Vector3 ComputeUnnormalizedAverageLocalNormal(float& outConsistency,
                                                               int& outValidCount) const;
};
