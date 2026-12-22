#pragma once
#include <openxr/openxr.h>

namespace re4t::vr
{
	inline XrVector3f operator+(const XrVector3f& a, const XrVector3f& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	inline XrVector3f operator-(const XrVector3f& a, const XrVector3f& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	inline XrVector3f operator*(const XrVector3f& a, float s) { return { a.x * s, a.y * s, a.z * s }; }
	inline XrQuaternionf Conjugate(const XrQuaternionf& q) { return { -q.x, -q.y, -q.z, q.w }; }

	inline XrQuaternionf operator*(const XrQuaternionf& a, const XrQuaternionf& b)
	{
		return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
			a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
	}

	inline XrVector3f Rotate(const XrQuaternionf& q, const XrVector3f& v)
	{
		const XrVector3f t = { 2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x) };
		return { v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z, v.z + q.w * t.z + q.x * t.y - q.y * t.x };
	}
}
