local PI = math.pi
-- math.pi as it comes back out of a 32-bit float
local F32_PI = 3.1415927410125732
local IDENTITY = quaternion(0, 0, 0, 1)
local ZERO = vector(0, 0, 0)

local function approx(a: number, b: number): boolean
    return math.abs(a - b) < 1e-4
end

local function vec_approx(a: vector, b: vector): boolean
    return approx(a.x, b.x) and approx(a.y, b.y) and approx(a.z, b.z)
end

local function quat_approx(a: quaternion, b: quaternion): boolean
    return approx(a.x, b.x) and approx(a.y, b.y) and approx(a.z, b.z) and approx(a.s, b.s)
end

-- Same rotation, either sign
local function rot_approx(a: quaternion, b: quaternion): boolean
    return quat_approx(a, b) or quat_approx(a, -b)
end

-- ll.Euler2Rot
assert(typeof(ll.Euler2Rot(ZERO)) == "quaternion")
assert(ll.Euler2Rot(ZERO) == IDENTITY)
assert(quat_approx(ll.Euler2Rot(vector(PI / 2, 0, 0)), quaternion(0.70710678, 0, 0, 0.70710678)))
assert(quat_approx(ll.Euler2Rot(vector(0, PI / 2, 0)), quaternion(0, 0.70710678, 0, 0.70710678)))
assert(quat_approx(ll.Euler2Rot(vector(0, 0, PI / 2)), quaternion(0, 0, 0.70710678, 0.70710678)))
assert(rot_approx(ll.Euler2Rot(vector(PI, 0, 0)), quaternion(1, 0, 0, 0)))
assert(rot_approx(ll.Euler2Rot(vector(0, 0, PI)), quaternion(0, 0, 1, 0)))
-- Angles are reduced to the smallest equivalent before use
assert(rot_approx(ll.Euler2Rot(vector(0, 0, PI / 2 + 2 * PI)), ll.Euler2Rot(vector(0, 0, PI / 2))))
-- Where the combined rotation sends the X and Z axes
do
    local x, y, z = 0.1, 0.2, 0.3
    local cx, sx = math.cos(x), math.sin(x)
    local cy, sy = math.cos(y), math.sin(y)
    local cz, sz = math.cos(z), math.sin(z)
    local rot = ll.Euler2Rot(vector(x, y, z))
    assert(vec_approx(vector(1, 0, 0) * rot, vector(cy * cz, sx * sy * cz + cx * sz, -cx * sy * cz + sx * sz)))
    assert(vec_approx(vector(0, 0, 1) * rot, vector(sy, -sx * cy, cx * cy)))
end
-- Nonsense angles must not blow up
assert(typeof(ll.Euler2Rot(vector(math.huge, -math.huge, 0 / 0))) == "quaternion")
assert(typeof(ll.Euler2Rot(vector(1e30, -1e30, 1e20))) == "quaternion")

-- ll.Rot2Euler
assert(typeof(ll.Rot2Euler(IDENTITY)) == "vector")
assert(ll.Rot2Euler(IDENTITY) == ZERO)
assert(vec_approx(ll.Rot2Euler(quaternion(0.70710678, 0, 0, 0.70710678)), vector(PI / 2, 0, 0)))
assert(vec_approx(ll.Rot2Euler(quaternion(0, 0, 0.70710678, 0.70710678)), vector(0, 0, PI / 2)))
-- Input is normalized first
assert(vec_approx(ll.Rot2Euler(quaternion(0, 0, 5, 5)), vector(0, 0, PI / 2)))
-- A degenerate quaternion is treated as identity
assert(ll.Rot2Euler(quaternion(0, 0, 0, 0)) == ZERO)
assert(ll.Rot2Euler(quaternion(0 / 0, 0, 0, 1)) == ZERO)
-- Gimbal lock puts the whole rotation in Y and Z
local gimbal = ll.Rot2Euler(ll.Euler2Rot(vector(0, PI / 2, 0)))
assert(gimbal.x == 0)
assert(math.abs(gimbal.y - PI / 2) < 1e-3)
-- Round trips away from gimbal lock
for _, euler in {vector(0.1, 0.2, 0.3), vector(-1, 0.5, 2), vector(3, -1.2, -3), vector(0, 0, -PI / 2)} do
    assert(vec_approx(ll.Rot2Euler(ll.Euler2Rot(euler)), euler), `round trip of {euler}`)
end

-- ll.Axes2Rot
assert(typeof(ll.Axes2Rot(vector(1, 0, 0), vector(0, 1, 0), vector(0, 0, 1))) == "quaternion")
assert(ll.Axes2Rot(vector(1, 0, 0), vector(0, 1, 0), vector(0, 0, 1)) == IDENTITY)
-- Negative trace, one case per largest diagonal element
assert(ll.Axes2Rot(vector(1, 0, 0), vector(0, -1, 0), vector(0, 0, -1)) == quaternion(1, 0, 0, 0))
assert(ll.Axes2Rot(vector(-1, 0, 0), vector(0, 1, 0), vector(0, 0, -1)) == quaternion(0, 1, 0, 0))
assert(ll.Axes2Rot(vector(-1, 0, 0), vector(0, -1, 0), vector(0, 0, 1)) == quaternion(0, 0, 1, 0))
-- Inverse of the quaternion axis accessors
for _, euler in {vector(0.1, 0.2, 0.3), vector(-1, 0.5, 2), vector(3, -1.2, -3)} do
    local rot = ll.Euler2Rot(euler)
    local rebuilt = ll.Axes2Rot(quaternion.tofwd(rot), quaternion.toleft(rot), quaternion.toup(rot))
    assert(rot_approx(rebuilt, rot), `axes round trip of {euler}`)
end
-- Positive trace does not normalize its result
assert(ll.Axes2Rot(vector(3, 0, 0), vector(0, 0, 0), vector(0, 0, 0)) == quaternion(0, 0, 0, 1))
assert(ll.Axes2Rot(vector(8, 0, 0), vector(0, 0, 0), vector(0, 0, 0)) == quaternion(0, 0, 0, 1.5))

-- ll.AxisAngle2Rot
assert(typeof(ll.AxisAngle2Rot(vector(0, 0, 1), 0)) == "quaternion")
assert(ll.AxisAngle2Rot(vector(0, 0, 1), 0) == IDENTITY)
assert(ll.AxisAngle2Rot(ZERO, 0) == IDENTITY)
assert(quat_approx(ll.AxisAngle2Rot(vector(0, 0, 1), PI / 2), quaternion(0, 0, 0.70710678, 0.70710678)))
assert(quat_approx(ll.AxisAngle2Rot(vector(1, 0, 0), PI), quaternion(1, 0, 0, 0)))
-- Axis is normalized first
assert(quat_approx(ll.AxisAngle2Rot(vector(0, 0, 10), PI / 2), quaternion(0, 0, 0.70710678, 0.70710678)))
-- A zero axis leaves only the scalar part, which normalizes to +-1
assert(quat_approx(ll.AxisAngle2Rot(ZERO, 1), IDENTITY))
assert(quat_approx(ll.AxisAngle2Rot(ZERO, 2 * PI), quaternion(0, 0, 0, -1)))

-- ll.Rot2Angle / ll.Rot2Axis
assert(typeof(ll.Rot2Angle(IDENTITY)) == "number")
assert(typeof(ll.Rot2Axis(IDENTITY)) == "vector")
assert(ll.Rot2Angle(IDENTITY) == 0)
assert(ll.Rot2Axis(IDENTITY) == ZERO)
assert(ll.Rot2Angle(quaternion(1, 0, 0, 0)) == F32_PI)
assert(ll.Rot2Axis(quaternion(1, 0, 0, 0)) == vector(1, 0, 0))
assert(ll.Rot2Angle(quaternion(0, 0, 0, 0)) == 0)
assert(ll.Rot2Axis(quaternion(0, 0, 0, 0)) == ZERO)
assert(approx(ll.Rot2Angle(quaternion(0, 0, 0.70710678, 0.70710678)), PI / 2))
assert(vec_approx(ll.Rot2Axis(quaternion(0, 0, 0.70710678, 0.70710678)), vector(0, 0, 1)))
-- Input is normalized first
assert(approx(ll.Rot2Angle(quaternion(0, 0, 5, 5)), PI / 2))
assert(vec_approx(ll.Rot2Axis(quaternion(0, 0, 5, 5)), vector(0, 0, 1)))
-- Tiny rotations collapse to no rotation at all
assert(ll.Rot2Angle(quaternion(0.0001, 0, 0, 1)) == 0)
assert(ll.Rot2Axis(quaternion(0.0001, 0, 0, 1)) == ZERO)
-- Angles past PI come back as the short way round with the axis flipped
local long_way = quaternion(0, 0, math.sin(2.5), math.cos(2.5))
assert(approx(ll.Rot2Angle(long_way), 2 * PI - 5))
assert(vec_approx(ll.Rot2Axis(long_way), vector(0, 0, -1)))
-- Inverse of ll.AxisAngle2Rot
assert(approx(ll.Rot2Angle(ll.AxisAngle2Rot(vector(1, 2, 3), 1.25)), 1.25))
assert(vec_approx(ll.Rot2Axis(ll.AxisAngle2Rot(vector(0, 3, 4), 1.25)), vector(0, 0.6, 0.8)))

-- ll.AngleBetween
assert(typeof(ll.AngleBetween(IDENTITY, IDENTITY)) == "number")
assert(ll.AngleBetween(IDENTITY, IDENTITY) == 0)
assert(ll.AngleBetween(IDENTITY, quaternion(1, 0, 0, 0)) == F32_PI)
assert(ll.AngleBetween(quaternion(1, 0, 0, 0), IDENTITY) == F32_PI)
assert(ll.AngleBetween(quaternion(0, 0, 0, 0), quaternion(0, 0, 0, 0)) == 0)
local quarter_z = ll.Euler2Rot(vector(0, 0, PI / 2))
assert(approx(ll.AngleBetween(IDENTITY, quarter_z), PI / 2))
assert(approx(ll.AngleBetween(quarter_z, IDENTITY), PI / 2))
assert(ll.AngleBetween(quarter_z, quarter_z) == 0)
assert(approx(ll.AngleBetween(ll.Euler2Rot(vector(0, 0, 0.25)), ll.Euler2Rot(vector(0, 0, 1.5))), 1.25))
-- Inputs are normalized first
assert(approx(ll.AngleBetween(quaternion(0, 0, 0, 7), quaternion(0, 0, 5, 5)), PI / 2))

-- ll.RotBetween
assert(typeof(ll.RotBetween(vector(1, 0, 0), vector(0, 1, 0))) == "quaternion")
assert(ll.RotBetween(vector(1, 0, 0), vector(1, 0, 0)) == IDENTITY)
assert(ll.RotBetween(vector(1, 0, 0), vector(25, 0, 0)) == IDENTITY)
-- Zero-length vectors give no rotation
assert(ll.RotBetween(ZERO, vector(1, 0, 0)) == IDENTITY)
assert(ll.RotBetween(vector(1, 0, 0), ZERO) == IDENTITY)
assert(ll.RotBetween(vector(1e-6, 0, 0), vector(0, 1, 0)) == IDENTITY)
-- Anti-parallel picks an axis orthogonal to the start vector
assert(ll.RotBetween(vector(0, 1, 0), vector(0, -1, 0)) == quaternion(1, 0, 0, 0))
assert(ll.RotBetween(vector(0, 0, 2), vector(0, 0, -3)) == quaternion(1, 0, 0, 0))
-- Unless the start vector lies along X, then it's Z
assert(ll.RotBetween(vector(1, 0, 0), vector(-1, 0, 0)) == quaternion(0, 0, 1, 0))
assert(ll.RotBetween(vector(-4, 0, 0), vector(1, 0, 0)) == quaternion(0, 0, 1, 0))
assert(quat_approx(ll.RotBetween(vector(1, 0, 0), vector(0, 1, 0)), quaternion(0, 0, 0.70710678, 0.70710678)))
assert(quat_approx(ll.RotBetween(vector(0, 3, 0), vector(0, 0, 0.5)), quaternion(0.70710678, 0, 0, 0.70710678)))
-- The result rotates the start direction onto the end direction
for _, pair in {{vector(1, 2, 3), vector(-3, 1, 0.5)}, {vector(0.2, 0, -1), vector(4, 4, 4)}} do
    local from, to = pair[1], pair[2]
    local rotated = vector.normalize(from) * ll.RotBetween(from, to)
    assert(vec_approx(rotated, vector.normalize(to)), `rotation from {from} to {to}`)
end

-- Bad argument types are errors
assert(not pcall(ll.Rot2Euler, vector(0, 0, 0)))
assert(not pcall(ll.Euler2Rot, IDENTITY))
assert(not pcall(ll.Axes2Rot, vector(1, 0, 0), vector(0, 1, 0)))
assert(not pcall(ll.AxisAngle2Rot, vector(0, 0, 1), "nope"))
assert(not pcall(ll.Rot2Axis, 1))
assert(not pcall(ll.Rot2Angle, nil))
assert(not pcall(ll.AngleBetween, IDENTITY))
assert(not pcall(ll.RotBetween, vector(1, 0, 0), IDENTITY))

return "OK"
