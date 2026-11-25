#!/usr/bin/env python3
"""Write a Second Life .anim file from a description in JSON.

    slanim.py wave.json wave.anim

{ "duration": 2.0, "loop": true, "priority": 4, "ease_in": 0.3, "ease_out": 0.3,
  "joints": { "mShoulderRight": { "rot": [[0.0, [-80, 0, 0]], [1.0, [-80, 0, 30]]] },
              "mPelvis":        { "pos": [[0.0, [0, 0, 0.1]]] } } }

A rotation key is [seconds, [x, y, z]] in degrees about the joint's own axes (x forward, y left,
z up), applied x then y then z; a position key is in metres. A joint not named keeps whatever
other animations give it."""
import json, math, struct, sys

def quat(deg):
    x, y, z = (math.radians(a) / 2 for a in deg)
    qx = (math.sin(x), 0, 0, math.cos(x)); qy = (0, math.sin(y), 0, math.cos(y)); qz = (0, 0, math.sin(z), math.cos(z))
    def mul(a, b):
        ax, ay, az, aw = a; bx, by, bz, bw = b
        return (aw*bx + ax*bw + ay*bz - az*by, aw*by - ax*bz + ay*bw + az*bx,
                aw*bz + ax*by - ay*bx + az*bw, aw*bw - ax*bx - ay*by - az*bz)
    q = mul(qz, mul(qy, qx))
    return tuple(-c for c in q) if q[3] < 0 else q

def u16(value, low, high):
    return max(0, min(65535, int(round((value - low) / (high - low) * 65535))))

def write(spec, path):
    duration = float(spec["duration"])
    loop = bool(spec.get("loop", False))
    out = struct.pack("<HHif", 1, 0, int(spec.get("priority", 3)), duration)
    out += b"\0"                                  # no facial expression
    out += struct.pack("<ffiff", float(spec.get("loop_in", 0.0)), float(spec.get("loop_out", duration)),
                       int(loop), float(spec.get("ease_in", 0.3)), float(spec.get("ease_out", 0.3)))
    out += struct.pack("<II", 1, len(spec["joints"]))   # hand pose: relaxed
    for name, keys in spec["joints"].items():
        out += name.encode() + b"\0" + struct.pack("<i", int(keys.get("priority", spec.get("priority", 3))))
        rot = keys.get("rot", [])
        out += struct.pack("<i", len(rot))
        for t, deg in rot:
            q = quat(deg)
            out += struct.pack("<HHHH", u16(t, 0, duration), *(u16(c, -1, 1) for c in q[:3]))
        pos = keys.get("pos", [])
        out += struct.pack("<i", len(pos))
        for t, p in pos:
            out += struct.pack("<HHHH", u16(t, 0, duration), *(u16(c, -5, 5) for c in p))
    out += struct.pack("<i", 0)                   # no constraints
    open(path, "wb").write(out)

if __name__ == "__main__":
    write(json.load(open(sys.argv[1])), sys.argv[2])
