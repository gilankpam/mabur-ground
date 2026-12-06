#pragma once

#include <cmath>
#include <openxr/openxr.h>

namespace maburquest {

struct Vec3 {
  float x = 0.f;
  float y = 0.f;
  float z = 0.f;
};

struct Quat {
  float x = 0.f;
  float y = 0.f;
  float z = 0.f;
  float w = 1.f;
};

struct Pose {
  Vec3 pos{};
  Quat rot{};
};

struct Ray {
  Vec3 origin{};
  Vec3 dir{0.f, 0.f, -1.f};
};

struct Mat4 {
  float m[16] = {
      1.f, 0.f, 0.f, 0.f,
      0.f, 1.f, 0.f, 0.f,
      0.f, 0.f, 1.f, 0.f,
      0.f, 0.f, 0.f, 1.f,
  };
};

inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

inline Vec3 cross(Vec3 a, Vec3 b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

inline float length(Vec3 a) { return std::sqrt(dot(a, a)); }

inline Vec3 normalize(Vec3 a) {
  const float len = length(a);
  if (len < 1e-6f) return {0.f, 0.f, 0.f};
  return a * (1.f / len);
}

inline Quat normalize(Quat q) {
  const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  if (len < 1e-6f) return {0.f, 0.f, 0.f, 1.f};
  const float inv = 1.f / len;
  return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

inline Quat conjugate(Quat q) { return {-q.x, -q.y, -q.z, q.w}; }

inline Quat operator*(Quat a, Quat b) {
  return {
      a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
      a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
      a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
      a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
  };
}

inline Vec3 rotateVec(Quat q, Vec3 v) {
  const Vec3 u{q.x, q.y, q.z};
  const float s = q.w;
  return u * (2.f * dot(u, v)) + v * (s * s - dot(u, u)) + cross(u, v) * (2.f * s);
}

inline Quat quatFromYawPitch(float yawRad, float pitchRad) {
  const float hy = yawRad * 0.5f;
  const float hp = pitchRad * 0.5f;
  const Quat qYaw{0.f, std::sin(hy), 0.f, std::cos(hy)};
  const Quat qPitch{std::sin(hp), 0.f, 0.f, std::cos(hp)};
  return normalize(qYaw * qPitch);
}

// Orients a quad whose front face is +Z so it faces toward `target` (typically the head).
inline Quat billboardTowards(Vec3 from, Vec3 target, bool lockRoll = true) {
  Vec3 forward = normalize(target - from);
  if (length(forward) < 1e-5f) forward = {0.f, 0.f, 1.f};
  Vec3 up{0.f, 1.f, 0.f};
  if (std::fabs(dot(forward, up)) > 0.98f) up = {0.f, 0.f, 1.f};
  Vec3 right = normalize(cross(up, forward));
  if (lockRoll) up = cross(forward, right);
  // Rotation matrix columns: right (X), up (Y), forward (Z) -> quaternion.
  const float m00 = right.x, m01 = up.x, m02 = forward.x;
  const float m10 = right.y, m11 = up.y, m12 = forward.y;
  const float m20 = right.z, m21 = up.z, m22 = forward.z;
  const float trace = m00 + m11 + m22;
  Quat q;
  if (trace > 0.f) {
    const float s = std::sqrt(trace + 1.f) * 2.f;
    q.w = 0.25f * s;
    q.x = (m21 - m12) / s;
    q.y = (m02 - m20) / s;
    q.z = (m10 - m01) / s;
  } else if (m00 > m11 && m00 > m22) {
    const float s = std::sqrt(1.f + m00 - m11 - m22) * 2.f;
    q.w = (m21 - m12) / s;
    q.x = 0.25f * s;
    q.y = (m01 + m10) / s;
    q.z = (m02 + m20) / s;
  } else if (m11 > m22) {
    const float s = std::sqrt(1.f + m11 - m00 - m22) * 2.f;
    q.w = (m02 - m20) / s;
    q.x = (m01 + m10) / s;
    q.y = 0.25f * s;
    q.z = (m12 + m21) / s;
  } else {
    const float s = std::sqrt(1.f + m22 - m00 - m11) * 2.f;
    q.w = (m10 - m01) / s;
    q.x = (m02 + m20) / s;
    q.y = (m12 + m21) / s;
    q.z = 0.25f * s;
  }
  return normalize(q);
}

inline Pose fromXrPose(const XrPosef& p) {
  return {{p.position.x, p.position.y, p.position.z},
          {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}};
}

inline XrPosef toXrPose(const Pose& p) {
  return {{p.rot.x, p.rot.y, p.rot.z, p.rot.w}, {p.pos.x, p.pos.y, p.pos.z}};
}

inline Pose composePose(const Pose& a, const Pose& b) {
  return {a.pos + rotateVec(a.rot, b.pos), normalize(a.rot * b.rot)};
}

inline Pose inversePose(const Pose& p) {
  const Quat invRot = conjugate(normalize(p.rot));
  return {rotateVec(invRot, p.pos * -1.f), invRot};
}

inline Quat nlerpQuat(Quat a, Quat b, float t) {
  a = normalize(a);
  b = normalize(b);
  const float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
  if (d < 0.f) {
    b = {-b.x, -b.y, -b.z, -b.w};
  }
  const float u = 1.f - t;
  return normalize({a.x * u + b.x * t, a.y * u + b.y * t, a.z * u + b.z * t, a.w * u + b.w * t});
}

inline Vec3 worldToLocalPoint(const Pose& frame, Vec3 worldPt) {
  return rotateVec(conjugate(frame.rot), worldPt - frame.pos);
}

inline Ray worldToLocalRay(const Pose& frame, const Ray& r) {
  const Quat inv = conjugate(frame.rot);
  return {rotateVec(inv, r.origin - frame.pos), normalize(rotateVec(inv, r.dir))};
}

inline Mat4 operator*(const Mat4& a, const Mat4& b) {
  Mat4 out{};
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      float sum = 0.f;
      for (int k = 0; k < 4; ++k) sum += a.m[k * 4 + r] * b.m[c * 4 + k];
      out.m[c * 4 + r] = sum;
    }
  }
  return out;
}

inline Mat4 mat4FromPose(const Pose& p, Vec3 scale = {1.f, 1.f, 1.f}) {
  const float x = p.rot.x, y = p.rot.y, z = p.rot.z, w = p.rot.w;
  const float xx = x * x, yy = y * y, zz = z * z;
  const float xy = x * y, xz = x * z, yz = y * z;
  const float wx = w * x, wy = w * y, wz = w * z;

  Mat4 res{};
  res.m[0] = (1.f - 2.f * (yy + zz)) * scale.x;
  res.m[1] = (2.f * (xy + wz)) * scale.x;
  res.m[2] = (2.f * (xz - wy)) * scale.x;
  res.m[3] = 0.f;

  res.m[4] = (2.f * (xy - wz)) * scale.y;
  res.m[5] = (1.f - 2.f * (xx + zz)) * scale.y;
  res.m[6] = (2.f * (yz + wx)) * scale.y;
  res.m[7] = 0.f;

  res.m[8] = (2.f * (xz + wy)) * scale.z;
  res.m[9] = (2.f * (yz - wx)) * scale.z;
  res.m[10] = (1.f - 2.f * (xx + yy)) * scale.z;
  res.m[11] = 0.f;

  res.m[12] = p.pos.x;
  res.m[13] = p.pos.y;
  res.m[14] = p.pos.z;
  res.m[15] = 1.f;
  return res;
}

inline Mat4 mat4InverseRigid(const Pose& p) {
  return mat4FromPose({rotateVec(conjugate(p.rot), p.pos * -1.f), conjugate(p.rot)});
}

inline Mat4 mat4ProjectionFov(const XrFovf& fov, float nearZ = 0.05f, float farZ = 100.f) {
  const float l = std::tan(fov.angleLeft);
  const float r = std::tan(fov.angleRight);
  const float u = std::tan(fov.angleUp);
  const float d = std::tan(fov.angleDown);
  const float w = r - l;
  const float h = u - d;
  Mat4 out{};
  out.m[0] = 2.f / w;
  out.m[5] = 2.f / h;
  out.m[8] = (r + l) / w;
  out.m[9] = (u + d) / h;
  out.m[10] = -(farZ + nearZ) / (farZ - nearZ);
  out.m[11] = -1.f;
  out.m[14] = -(2.f * farZ * nearZ) / (farZ - nearZ);
  out.m[15] = 0.f;
  return out;
}

}  // namespace maburquest
