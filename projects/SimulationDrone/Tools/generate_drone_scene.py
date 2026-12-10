#!/usr/bin/env python3
"""Writes projects/SimulationDrone/Assets: a drone that flies a gate course.

    python3 projects/SimulationDrone/Tools/generate_drone_scene.py

Open the project in the editor and press Play. A quadrotor takes off from its
pad and races through eight gates, lap after lap, flown by a controller in
Lua (Scripts/Autopilot.lua) that only ever sets motor thrusts: the physics
engine does the flying. Press M or the button at the bottom right to fly it
yourself (W/S, A/D, Q/E, Space/Ctrl). The HUD shows the gate, lap times,
speed, the altimeter and a 16-beam LiDAR ring, and the four motor outputs.

The course is the COURSE list below; edit it and run this again to get a
different track. Rerunning overwrites the scene, models and scripts.
"""

import base64
import json
import math
import os
import shutil
import struct

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..", "Assets")

# Gate centres (x, height, z), flown in order and round again. Each gate faces
# along the line from the gate before it to the gate after it.
COURSE = [
    (0.0, 4.0, -14.0),
    (14.0, 5.5, -30.0),
    (34.0, 7.0, -26.0),
    (42.0, 5.0, -6.0),
    (30.0, 3.5, 12.0),
    (10.0, 6.0, 22.0),
    (-12.0, 8.0, 14.0),
    (-20.0, 5.0, -4.0),
]
PAD = (0.0, 0.0, 8.0)

GATE_WIDTH = 3.0   # the opening, m
GATE_HEIGHT = 2.6
BAR = 0.3          # frame thickness

# Body-frame motor positions, in the order Autopilot.lua numbers them.
ARM = 0.32
MOTORS = [(ARM, -ARM), (-ARM, ARM), (-ARM, -ARM), (ARM, ARM)]


# ── glTF ─────────────────────────────────────────────────────────────────────

def material(color, metallic=0.0, roughness=0.6, emissive=None, strength=1.0):
    m = {"pbrMetallicRoughness": {"baseColorFactor": list(color) + [1.0], "metallicFactor": metallic,
                                  "roughnessFactor": roughness}}
    if emissive:
        m["emissiveFactor"] = list(emissive)
        if strength != 1.0:
            m["extensions"] = {"KHR_materials_emissive_strength": {"emissiveStrength": strength}}
    return m


def write_gltf(path, primitives):
    """primitives: (positions, normals, indices, material) per part; one mesh, one node."""
    blob = b""
    views, accessors, parts, materials = [], [], [], []

    def add_view(data):
        nonlocal blob
        blob += b"\0" * (-len(blob) % 4)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)})
        blob += data
        return len(views) - 1

    for positions, normals, indices, mat in primitives:
        p = add_view(b"".join(struct.pack("<3f", *v) for v in positions))
        n = add_view(b"".join(struct.pack("<3f", *v) for v in normals))
        i = add_view(b"".join(struct.pack("<I", v) for v in indices))
        lo = [min(v[k] for v in positions) for k in range(3)]
        hi = [max(v[k] for v in positions) for k in range(3)]
        accessors += [
            {"bufferView": p, "componentType": 5126, "count": len(positions), "type": "VEC3", "min": lo, "max": hi},
            {"bufferView": n, "componentType": 5126, "count": len(normals), "type": "VEC3"},
            {"bufferView": i, "componentType": 5125, "count": len(indices), "type": "SCALAR"},
        ]
        materials.append(mat)
        base = len(accessors) - 3
        parts.append({"attributes": {"POSITION": base, "NORMAL": base + 1}, "indices": base + 2,
                      "material": len(materials) - 1})

    gltf = {
        "asset": {"version": "2.0", "generator": "SimulationDrone"},
        "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": parts}],
        "materials": materials,
        "buffers": [{"byteLength": len(blob),
                     "uri": "data:application/octet-stream;base64," + base64.b64encode(blob).decode()}],
        "bufferViews": views, "accessors": accessors,
    }
    if any("extensions" in m for m in materials):
        gltf["extensionsUsed"] = ["KHR_materials_emissive_strength"]
    with open(path, "w") as f:
        json.dump(gltf, f)


def cube():
    """A unit cube centred on the origin: positions, normals, indices."""
    faces = [((1, 0, 0), (0, 0, -1), (0, 1, 0)), ((-1, 0, 0), (0, 0, 1), (0, 1, 0)),
             ((0, 1, 0), (1, 0, 0), (0, 0, -1)), ((0, -1, 0), (1, 0, 0), (0, 0, 1)),
             ((0, 0, 1), (1, 0, 0), (0, 1, 0)), ((0, 0, -1), (-1, 0, 0), (0, 1, 0))]
    positions, normals, indices = [], [], []
    for n, u, v in faces:
        base = len(positions)
        for su, sv in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            positions.append(tuple(0.5 * n[i] + 0.5 * su * u[i] + 0.5 * sv * v[i] for i in range(3)))
            normals.append(n)
        indices += [base, base + 1, base + 2, base, base + 2, base + 3]
    return positions, normals, indices


def checker_ground(size, cells, top):
    """A flat square at height `top` in two alternating colours: one primitive per colour."""
    tiles = ([], [], []), ([], [], [])
    step = size / cells
    for i in range(cells):
        for j in range(cells):
            positions, normals, indices = tiles[(i + j) % 2]
            x0, z0 = -size / 2 + i * step, -size / 2 + j * step
            base = len(positions)
            positions += [(x0, top, z0), (x0, top, z0 + step), (x0 + step, top, z0 + step), (x0 + step, top, z0)]
            normals += [(0, 1, 0)] * 4
            indices += [base, base + 1, base + 2, base, base + 2, base + 3]
    return tiles


BOXES = {  # model name: material
    "Graphite": material((0.08, 0.09, 0.1), 0.4, 0.45),
    "Carbon": material((0.03, 0.03, 0.035), 0.2, 0.35),
    "Accent": material((0.1, 0.55, 0.75), 0.1, 0.35, (0.1, 0.6, 0.9), 2.0),
    "Motor": material((0.55, 0.57, 0.6), 0.9, 0.3),
    "Blade": material((0.85, 0.87, 0.9), 0.0, 0.5),
    "NavGreen": material((0.1, 0.9, 0.2), 0.0, 0.4, (0.1, 1.0, 0.25), 6.0),
    "NavRed": material((0.9, 0.1, 0.08), 0.0, 0.4, (1.0, 0.1, 0.05), 6.0),
    "GateFrame": material((1.0, 0.32, 0.04), 0.0, 0.5, (0.55, 0.1, 0.01)),
    "Pole": material((0.22, 0.23, 0.25), 0.6, 0.5),
    "Pad": material((0.16, 0.17, 0.19), 0.1, 0.8),
    "PadLight": material((0.95, 0.95, 1.0), 0.0, 0.4, (0.9, 0.95, 1.0), 5.0),
    "Pylon": material((0.8, 0.12, 0.1), 0.0, 0.55),
    "Container": material((0.12, 0.3, 0.55), 0.3, 0.6),
    "Hangar": material((0.55, 0.56, 0.58), 0.5, 0.55),
    "Beacon": material((0.2, 0.9, 1.0), 0.0, 0.3, (0.2, 0.9, 1.0), 8.0),
}


def write_models():
    models = os.path.join(ROOT, "Models")
    os.makedirs(models, exist_ok=True)
    for name, mat in BOXES.items():
        write_gltf(os.path.join(models, name + ".gltf"), [cube() + (mat,)])
    # A unit square the Ground entity scales up, so its collider and its look stay one size.
    light, dark = checker_ground(1.0, 60, 0.5)
    write_gltf(os.path.join(models, "Ground.gltf"), [
        light + (material((0.24, 0.3, 0.22), 0.0, 0.95),),
        dark + (material((0.18, 0.23, 0.17), 0.0, 0.95),),
    ])


# ── scene YAML ───────────────────────────────────────────────────────────────

entities = []  # in the order they are written; a parent always comes before its children
by_id = {}


def fmt(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, (tuple, list)):
        return "[" + ", ".join(f"{x:.5g}" for x in v) + "]"
    if isinstance(v, str):
        return '"' + v.replace('"', '\\"') + '"'
    return f"{v:.5g}" if isinstance(v, float) else str(v)


def entity(tag, translation=(0, 0, 0), rotation=(0, 0, 0), scale=(1, 1, 1), components=(), parent=0):
    """Adds one entity, listed under its parent, and returns its id."""
    uid = 7001 + len(entities)
    record = {"id": uid, "tag": tag, "transform": (translation, rotation, scale), "components": components,
              "parent": parent, "children": []}
    entities.append(record)
    by_id[uid] = record
    if parent:
        by_id[parent]["children"].append(uid)
    return uid


def scene_lines():
    lines = []
    for e in entities:
        translation, rotation, scale = e["transform"]
        lines += [f"  - Entity: {e['id']}", "    TagComponent:", f"      Tag: {e['tag']}", "    TransformComponent:",
                  f"      Translation: {fmt(translation)}", f"      Rotation: {fmt(rotation)}",
                  f"      Scale: {fmt(scale)}"]
        for name, fields in e["components"]:
            lines.append(f"    {name}:")
            lines += [f"      {key}: {fmt(value)}" for key, value in fields.items()]
        lines += ["    RelationshipComponent:", f"      Parent: {e['parent']}"]
        if e["children"]:
            lines.append("      Children:")
            lines += [f"        - {c}" for c in e["children"]]
        else:
            lines.append("      Children: []")
    return lines


def model(name):
    return ("Model3DComponent", {"ModelPath": f"Models/{name}.gltf"})


def static_box(friction=0.6):
    """A static body whose box collider is the entity's own scale (the unit cube model fills it exactly)."""
    return [("RigidBody3DComponent", {"BodyType": 0, "Mass": 1.0, "LinearDamping": 0.05, "AngularDamping": 0.05,
                                      "IsSensor": False}),
            ("BoxCollider3DComponent", {"Offset": (0, 0, 0), "HalfExtent": (0.5, 0.5, 0.5), "Friction": friction,
                                        "Restitution": 0.1})]


def solid(tag, position, size, look, rotation=(0, 0, 0)):
    return entity(tag, position, rotation, size, static_box() + [model(look)])


def rotate_y(x, z, yaw):
    """A local (x, z) offset turned by yaw about +Y, as the engine turns an entity."""
    return x * math.cos(yaw) + z * math.sin(yaw), -x * math.sin(yaw) + z * math.cos(yaw)


# ── the world ────────────────────────────────────────────────────────────────

def write_ground_and_scenery():
    entity("Ground", (0, -0.5, 0), scale=(240, 1, 240), components=static_box(0.8) + [model("Ground")])

    pad_x, _, pad_z = PAD
    solid("Launch Pad", (pad_x, 0.1, pad_z), (2.6, 0.2, 2.6), "Pad")
    for i, (dx, dz) in enumerate([(-1.1, -1.1), (1.1, -1.1), (-1.1, 1.1), (1.1, 1.1)]):
        entity(f"Pad Light {i + 1}", (pad_x + dx, 0.22, pad_z + dz), scale=(0.18, 0.04, 0.18),
               components=[model("PadLight")])

    # Things for the LiDAR to see, and for the eye to judge speed by.
    for i, (x, z, h) in enumerate([(8, -6, 6), (24, -38, 9), (48, -18, 7), (40, 18, 8), (20, 32, 6),
                                   (-4, 30, 10), (-28, 20, 7), (-32, -14, 9), (-10, -28, 6)]):
        solid(f"Pylon {i + 1}", (x, h / 2, z), (0.7, h, 0.7), "Pylon")
    for i, (x, z, yaw) in enumerate([(56, -30, 0.3), (58, -27, 0.3), (-40, 34, 1.2), (-38, 38, 1.2)]):
        solid(f"Container {i + 1}", (x, 1.3, z), (6.0, 2.6, 2.4), "Container", (0, yaw, 0))
    solid("Container 5", (57, 3.9, -28.5), (6.0, 2.6, 2.4), "Container", (0, 0.45, 0))
    solid("Hangar", (-46, 5, -34), (22, 10, 14), "Hangar", (0, 0.5, 0))


def write_gates():
    n = len(COURSE)
    half_w, half_h = GATE_WIDTH / 2 + BAR / 2, GATE_HEIGHT / 2 + BAR / 2
    span_w, span_h = GATE_WIDTH + 2 * BAR, GATE_HEIGHT + 2 * BAR
    for i, (x, y, z) in enumerate(COURSE):
        before, after = COURSE[i - 1], COURSE[(i + 1) % n]
        yaw = math.atan2(after[0] - before[0], after[2] - before[2])
        rot = (0, yaw, 0)
        name = f"Gate {i + 1}"
        # The centre and facing the autopilot reads; no body, so rays and the drone pass through.
        entity(name, (x, y, z), rot)
        for part, (lx, ly), size in [("left", (-half_w, 0), (BAR, span_h, BAR)),
                                     ("right", (half_w, 0), (BAR, span_h, BAR)),
                                     ("top", (0, half_h), (span_w, BAR, BAR)),
                                     ("bottom", (0, -half_h), (span_w, BAR, BAR))]:
            ox, oz = rotate_y(lx, 0, yaw)
            solid(f"{name} {part}", (x + ox, y + ly, z + oz), size, "GateFrame", rot)
        foot = y - half_h - BAR / 2
        solid(f"{name} pole", (x, foot / 2, z), (0.16, foot, 0.16), "Pole", rot)


def write_drone():
    """The rigid body and the script on one entity; everything you see is a child of it."""
    pad_x, _, pad_z = PAD
    drone = entity("Drone", (pad_x, 0.27, pad_z), components=[
        ("RigidBody3DComponent", {"BodyType": 2, "Mass": 1.0, "LinearDamping": 0.15, "AngularDamping": 0.4,
                                  "IsSensor": False}),
        ("BoxCollider3DComponent", {"Offset": (0, 0, 0), "HalfExtent": (0.22, 0.06, 0.22), "Friction": 0.5,
                                    "Restitution": 0.05}),
        ("ScriptComponent", {"ScriptPath": "Scripts/Autopilot.lua", "Enabled": True}),
    ])
    parts = [
        ("Hull", (0, 0, 0), (0, 0, 0), (0.34, 0.1, 0.42), "Graphite"),
        ("Canopy", (0, 0.065, -0.02), (0, 0, 0), (0.2, 0.04, 0.26), "Accent"),
        ("Camera Pod", (0, -0.035, -0.17), (0, 0, 0), (0.08, 0.05, 0.08), "Carbon"),
        ("Arm A", (0, 0.01, 0), (0, 0.7854, 0), (0.94, 0.035, 0.06), "Carbon"),
        ("Arm B", (0, 0.01, 0), (0, -0.7854, 0), (0.94, 0.035, 0.06), "Carbon"),
        ("Nav Light FL", (-0.12, 0.0, -0.215), (0, 0, 0), (0.04, 0.025, 0.02), "NavGreen"),
        ("Nav Light FR", (0.12, 0.0, -0.215), (0, 0, 0), (0.04, 0.025, 0.02), "NavGreen"),
        ("Nav Light RL", (-0.12, 0.0, 0.215), (0, 0, 0), (0.04, 0.025, 0.02), "NavRed"),
        ("Nav Light RR", (0.12, 0.0, 0.215), (0, 0, 0), (0.04, 0.025, 0.02), "NavRed"),
    ]
    for i, (mx, mz) in enumerate(MOTORS):
        parts.append((f"Motor {i + 1}", (mx, 0.035, mz), (0, 0, 0), (0.075, 0.07, 0.075), "Motor"))
        parts.append((f"Rotor {i + 1}", (mx, 0.075, mz), (0, 0.8 * i, 0), (0.38, 0.008, 0.045), "Blade"))
    for tag, pos, rot, size, look in parts:
        entity(tag, pos, rot, size, [model(look)], parent=drone)


def write_camera_and_light():
    entity("Sun", (0, 30, 0), (-0.75, 2.2, 0), components=[("DirectionalLightComponent", {
        "Color": (1.0, 0.9, 0.78), "Intensity": 1.9, "CastShadows": True})])
    pad_x, _, pad_z = PAD
    entity("Chase Camera", (pad_x, 1.4, pad_z + 3.6), (-0.2, 0, 0), components=[
        ("CameraComponent", {"ProjectionType": 0, "PerspectiveFOV": 1.0, "PerspectiveNear": 0.05,
                             "PerspectiveFar": 600, "OrthographicSize": 10, "OrthographicNear": -1,
                             "OrthographicFar": 1, "Primary": True, "FixedAspectRatio": False}),
        ("ScriptComponent", {"ScriptPath": "Scripts/ChaseCamera.lua", "Enabled": True})])
    x, y, z = COURSE[0]
    entity("Next Gate Marker", (x, y + 2.3, z), (0.785, 0, 0), (0.35, 0.35, 0.35), [model("Beacon")])


# ── HUD ──────────────────────────────────────────────────────────────────────

def rect(anchor_min, anchor_max, pivot, position, size, order=0):
    return ("UIRectComponent", {"AnchorMin": anchor_min, "AnchorMax": anchor_max, "Pivot": pivot,
                                "Position": position, "Size": size, "Order": order, "Visible": True})


def panel_color(color, radius=10, border=1.0):
    return ("UIImageComponent", {"Color": color, "TexturePath": "", "CornerRadius": radius, "BorderWidth": border,
                                 "BorderColor": (1, 1, 1, 0.12)})


def label(value, size, align=0, color=(0.92, 0.95, 1.0, 1.0)):
    return ("UITextComponent", {"Text": value, "FontSize": size, "Color": color, "Align": align, "FontPath": ""})


def write_hud():
    # Each line of the panel: tag, initial text, font size, colour, top offset.
    rows = [
        ("HUD Title", "DRONE LAB", 14, (0.6, 0.68, 0.8, 1), 14),
        ("HUD Mode", "AUTOPILOT", 26, (0.45, 0.9, 1.0, 1), 34),
        ("HUD Gate", "Gate 1 / 8", 18, (0.92, 0.95, 1, 1), 72),
        ("HUD Lap", "Lap 1   0.0 s", 18, (0.92, 0.95, 1, 1), 98),
        ("HUD Speed", "Speed  0.0 m/s", 16, (0.75, 0.82, 0.92, 1), 132),
        ("HUD Altitude", "Altitude  --", 16, (0.75, 0.82, 0.92, 1), 156),
        ("HUD Lidar", "LiDAR  clear", 16, (0.75, 0.82, 0.92, 1), 180),
        ("HUD Motors", "MOTORS", 13, (0.6, 0.68, 0.8, 1), 214),
    ]
    panel = entity("HUD", components=[rect((0, 0), (0, 0), (0, 0), (20, 20), (300, 262)),
                                      panel_color((0.03, 0.05, 0.08, 0.78), 14)])
    for tag, value, size, color, top in rows:
        entity(tag, components=[rect((0, 0), (1, 0), (0.5, 0), (0, top), (-36, size + 6)),
                                label(value, size, 0, color)], parent=panel)
    for i in range(4):
        entity(f"HUD Motor {i + 1}", components=[
            rect((0, 0), (0, 0), (0, 0), (18 + i * 68, 236), (60, 9)),
            ("UIProgressBarComponent", {"Value": 0.0, "FillColor": (0.35, 0.8, 1.0, 1), "CornerRadius": 4,
                                        "BackgroundColor": (0.1, 0.12, 0.16, 0.9), "Interactable": False})],
            parent=panel)

    entity("Mode Button", components=[
        rect((1, 1), (1, 1), (1, 1), (-20, -20), (230, 50)), panel_color((0.95, 0.5, 0.15, 0.95), 12, 0.0),
        ("UIButtonComponent", {"NormalColor": (0.95, 0.5, 0.15, 0.95), "HoverColor": (1.0, 0.6, 0.25, 1.0),
                               "PressedColor": (0.7, 0.35, 0.1, 1.0), "Interactable": True}),
        label("Fly manually  (M)", 19, 1, (1, 1, 1, 1))])
    entity("Controls", components=[
        rect((0, 1), (0, 1), (0, 1), (20, -20), (660, 34)), panel_color((0.03, 0.05, 0.08, 0.7), 8, 0.0),
        label("Manual   W/S forward and back    A/D sideways    Q/E turn    Space/Ctrl climb and descend", 15, 1,
              (0.85, 0.9, 1.0, 0.9))])


HEADER = """Scene: GateRun
SceneFormat: 2
Environment:
  Environment:
    SkyColor: [0.55, 0.7, 0.92]
    GroundColor: [0.28, 0.3, 0.25]
    AmbientIntensity: 0.4
    Exposure: 1.05
  Sky:
    Mode: Procedural
    Intensity: 1
    SunSize: 2
    SunBrightness: 40
    AmbientFromSky: true
  Shadows:
    Enabled: true
    CascadeCount: 4
    Distance: 90
  SSAO:
    Enabled: true
  Bloom:
    Enabled: true
    Intensity: 0.05
Physics:
  TickRate: 240
  CollisionSteps: 1
  Gravity: [0, -9.81, 0]
Entities:"""


def main():
    write_models()
    write_ground_and_scenery()
    write_gates()
    write_drone()
    write_camera_and_light()
    write_hud()

    os.makedirs(os.path.join(ROOT, "Scenes"), exist_ok=True)
    with open(os.path.join(ROOT, "Scenes", "GateRun.unhuman"), "w") as f:
        f.write(HEADER + "\n" + "\n".join(scene_lines()) + "\n")
    scripts = os.path.join(ROOT, "Scripts")
    os.makedirs(scripts, exist_ok=True)
    for name in ("Autopilot.lua", "ChaseCamera.lua"):
        shutil.copyfile(os.path.join(HERE, "scripts", name), os.path.join(scripts, name))
    print("wrote", os.path.normpath(ROOT))


if __name__ == "__main__":
    main()
