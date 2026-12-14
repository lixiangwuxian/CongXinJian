#include "gizmo_controller.hpp"

#include "main.hpp"

#include "UnityEngine/Color.hpp"
#include "UnityEngine/GameObject.hpp"
#include "UnityEngine/Material.hpp"
#include "UnityEngine/LineRenderer.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/Shader.hpp"
#include "UnityEngine/Transform.hpp"

#include <cmath>

namespace {

using Vec3 = UnityEngine::Vector3;
using Quat = UnityEngine::Quaternion;
using Color = UnityEngine::Color;

constexpr float kSaberLineLen = 0.5f;
constexpr float kAxisLineLen  = 0.3f;
constexpr float kLineWidth    = 0.005f;

// Hold GC-rooted SafePtrUnity handles across frames so Boehm GC (GC_set_no_dls(1))
// cannot collect managed Unity wrappers while Gizmo lines remain active.
struct GizmoLine {
    SafePtrUnity<UnityEngine::GameObject> go{};
    SafePtrUnity<UnityEngine::Material> mat{};
};

GizmoLine g_saberLine{};
GizmoLine g_axisLine{};
GizmoLine g_normalLine{};
AdjustmentMode g_activeMode = AdjustmentMode::None;

template <typename T>
bool UnityAlive(SafePtrUnity<T> const& obj) {
    return obj.isAlive() && UnityEngine::Object::op_Implicit_bool(obj.ptr());
}

void MakeLine(GizmoLine& line, Color color) {
    line.go.clear();
    line.mat.clear();

    auto* go = UnityEngine::GameObject::New_ctor(StringW("EzST_Gizmo"));
    if (go == nullptr) {
        PaperLogger.warn("Gizmo: New_ctor returned null");
        return;
    }
    line.go = go;
    UnityEngine::Object::DontDestroyOnLoad(go);

    auto* lr = go->AddComponent<UnityEngine::LineRenderer*>();
    if (lr == nullptr) {
        PaperLogger.warn("Gizmo: AddComponent<LineRenderer> returned null");
        return;
    }

    lr->set_positionCount(2);
    lr->set_startWidth(kLineWidth);
    lr->set_endWidth(kLineWidth);
    lr->set_useWorldSpace(true);
    lr->SetPosition(0, Vec3{0, 0, 0});
    lr->SetPosition(1, Vec3{0, 0, 0});

    auto shader = UnityEngine::Shader::Find(StringW("Unlit/Color"));
    if (!shader) shader = UnityEngine::Shader::Find(StringW("UI/Default"));
    if (!shader) shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
    if (shader) {
        auto* mat = UnityEngine::Material::New_ctor(shader);
        if (mat != nullptr) {
            mat->set_color(color);
            lr->set_sharedMaterial(mat);
            line.mat = mat;
        }
    } else {
        PaperLogger.warn("Gizmo: no shader found");
    }
}

void DestroyLine(GizmoLine& line) {
    if (UnityAlive(line.go)) {
        UnityEngine::Object::Destroy(line.go.ptr());
    }
    if (UnityAlive(line.mat)) {
        UnityEngine::Object::Destroy(line.mat.ptr());
    }
    line.go.clear();
    line.mat.clear();
}

void SetLine(GizmoLine const& line, Vec3 start, Vec3 dir, float length) {
    if (!UnityAlive(line.go)) return;
    auto* lr = line.go.ptr()->GetComponent<UnityEngine::LineRenderer*>();
    if (lr == nullptr || !UnityEngine::Object::op_Implicit_bool(lr)) return;
    Vec3 end = {start.x + dir.x * length,
                start.y + dir.y * length,
                start.z + dir.z * length};
    lr->SetPosition(0, start);
    lr->SetPosition(1, end);
}

float VecLen(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

}  // namespace

namespace GizmoController {

void Show(AdjustmentMode mode) {
    Hide();
    g_activeMode = mode;

    MakeLine(g_saberLine, {0.2f, 1.0f, 0.2f, 0.8f});

    if (mode == AdjustmentMode::RotationAuto) {
        MakeLine(g_axisLine, {0.3f, 0.5f, 1.0f, 0.8f});
    } else if (mode == AdjustmentMode::SwingBenchmark) {
        MakeLine(g_normalLine, {1.0f, 0.7f, 0.2f, 0.8f});
    }
    PaperLogger.info("Gizmo: show (mode={})", AdjustmentModeToString(mode));
}

void Update(Vec3 controllerPos, Quat controllerRot, Quat saberRotation,
            Vec3 pivotLocal, Vec3 extraAxis) {
    auto pivotOffset = Quat::op_Multiply(controllerRot, pivotLocal);
    Vec3 pivotWorld = {controllerPos.x + pivotOffset.x,
                       controllerPos.y + pivotOffset.y,
                       controllerPos.z + pivotOffset.z};

    auto saberWorldRot = Quat::op_Multiply(controllerRot, saberRotation);
    Vec3 saberFwd{kSaberFwdX, kSaberFwdY, kSaberFwdZ};
    auto saberDir = Quat::op_Multiply(saberWorldRot, saberFwd);
    SetLine(g_saberLine, pivotWorld, saberDir, kSaberLineLen);

    if (VecLen(extraAxis) > 1e-4f) {
        auto worldAxis = Quat::op_Multiply(controllerRot, extraAxis);
        if (UnityAlive(g_axisLine.go)) SetLine(g_axisLine, pivotWorld, worldAxis, kAxisLineLen);
        if (UnityAlive(g_normalLine.go)) SetLine(g_normalLine, pivotWorld, worldAxis, kAxisLineLen);
    }
}

void Hide() {
    DestroyLine(g_saberLine);
    DestroyLine(g_axisLine);
    DestroyLine(g_normalLine);
    g_activeMode = AdjustmentMode::None;
}

}  // namespace GizmoController
