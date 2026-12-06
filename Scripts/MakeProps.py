# MakeProps.py - builds the dungeon props the KayKit pack lacks (a lever, up and pulled, a crank,
# the bridge it swings across a chasm, and a waystone) in Blender, coloured from the pack's own palette texture, and writes them to
# Assets/Models as glTF in KayKit's units (a floor tile is 2 x 2) with KayKit's material.
#
#   blender -b --factory-startup --python Scripts/MakeProps.py -- <Assets/Models dir> [preview.png]
#
# Original work for LegendsBelow (no third-party geometry).
import bpy
import json
import math
import os
import sys

argv = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
OUT = os.path.abspath(argv[0] if argv else "Assets/Models")
PREVIEW = argv[1] if len(argv) > 1 else None
TEXTURE = os.path.join(OUT, "dungeon_texture.png")
REFERENCE = os.path.join(OUT, "pillar_decorated.gltf")   # whose material ours copy

# The palette: 8 x 4 swatches, each a vertical gradient lighter at the top
SWATCHES = {
    "stone": (1, 0),      # the pack's pillars and walls
    "stone_dark": (0, 0), # their darker courses
    "iron": (0, 0),       # dark grey metal
    "wood": (4, 0),       # the barrels' brown
    "wood_red": (2, 0),   # the barrels' warmer wood
    "red": (3, 2),
    "brass": (1, 3),
    "rope": (1, 1),       # pale tan
    "rune": (6, 2),       # pale blue, lit by the waystone's light
}


def clear_scene():
    bpy.ops.object.select_all(action="SELECT")
    bpy.ops.object.delete()
    for block in (bpy.data.meshes, bpy.data.materials, bpy.data.images):
        for item in list(block):
            block.remove(item)


def palette_material():
    material = bpy.data.materials.new("texture")
    material.use_nodes = True
    nodes = material.node_tree.nodes
    image = nodes.new("ShaderNodeTexImage")
    image.image = bpy.data.images.load(TEXTURE)
    image.interpolation = "Closest"
    bsdf = nodes.get("Principled BSDF")
    material.node_tree.links.new(image.outputs["Color"], bsdf.inputs["Base Color"])
    bsdf.inputs["Roughness"].default_value = 0.9
    return material


def paint(obj, swatch):
    """UVs into a swatch, lighter toward the part's top (as KayKit's gradients shade by height)"""
    col, row = SWATCHES[swatch]
    mesh = obj.data
    if not mesh.uv_layers:
        mesh.uv_layers.new(name="UVMap")
    uv = mesh.uv_layers.active.data
    zs = [obj.matrix_world @ v.co for v in mesh.vertices]
    low = min(p.z for p in zs)
    high = max(p.z for p in zs)
    span = max(high - low, 1e-4)
    for loop in mesh.loops:
        z = zs[loop.vertex_index].z
        t = (z - low) / span
        u = (col + 0.5) / 8.0
        v_gltf = (row + 0.12 + 0.76 * (1.0 - t)) / 4.0   # glTF's v runs down the image
        uv[loop.index].uv = (u, 1.0 - v_gltf)


def finish(obj, swatch, bevel=0.0, smooth=False):
    if bevel > 0.0:
        modifier = obj.modifiers.new("bevel", "BEVEL")
        modifier.width = bevel
        modifier.segments = 2
        modifier.limit_method = "ANGLE"
        bpy.context.view_layer.objects.active = obj
        bpy.ops.object.modifier_apply(modifier=modifier.name)
    bpy.context.view_layer.objects.active = obj
    obj.select_set(True)
    bpy.ops.object.transform_apply(location=False, rotation=True, scale=True)
    if smooth:
        bpy.ops.object.shade_smooth_by_angle(angle=math.radians(40))
    else:
        bpy.ops.object.shade_flat()
    obj.select_set(False)
    paint(obj, swatch)
    return obj


def box(name, size, at, swatch, bevel=0.05):
    bpy.ops.mesh.primitive_cube_add(size=1.0, location=at)
    obj = bpy.context.active_object
    obj.name = name
    obj.scale = size
    return finish(obj, swatch, bevel)


def rod(name, radius, length, at, rotation, swatch, vertices=10, bevel=0.0):
    bpy.ops.mesh.primitive_cylinder_add(vertices=vertices, radius=radius, depth=length, location=at, rotation=rotation)
    obj = bpy.context.active_object
    obj.name = name
    return finish(obj, swatch, bevel, smooth=True)


def ball(name, radius, at, swatch):
    bpy.ops.mesh.primitive_uv_sphere_add(segments=10, ring_count=6, radius=radius, location=at)
    obj = bpy.context.active_object
    obj.name = name
    return finish(obj, swatch, smooth=True)


def stone_base(width, depth, height):
    parts = [box("base", (width, depth, height), (0, 0, height / 2), "stone", 0.06)]
    # a darker plinth course at the foot
    parts.append(box("plinth", (width + 0.12, depth + 0.12, 0.12), (0, 0, 0.06), "stone_dark", 0.03))
    return parts


def lever(pulled):
    """A stone block with an iron slot and a handle leaning back (up) or forward (pulled)"""
    parts = stone_base(0.9, 0.6, 0.55)
    top = 0.55
    parts.append(box("plate", (0.72, 0.26, 0.06), (0, 0, top + 0.03), "iron", 0.02))
    parts.append(rod("pivot", 0.09, 0.5, (0, 0, top + 0.08), (0, math.radians(90), 0), "iron", 12))
    angle = math.radians(-45 if pulled else 45)       # about the pivot's axis (x)
    length = 1.05
    mid = (0, -math.sin(angle) * length / 2, top + 0.08 + math.cos(angle) * length / 2)
    parts.append(rod("handle", 0.045, length, mid, (angle, 0, 0), "iron", 8))
    tip = (0, -math.sin(angle) * length, top + 0.08 + math.cos(angle) * length)
    parts.append(ball("grip", 0.12, tip, "red"))
    return parts


def crank():
    """A stone block bearing two wooden posts, an axle, and a wheel with a handle on its rim"""
    parts = stone_base(0.8, 0.7, 0.45)
    top = 0.45
    for x in (-0.28, 0.28):
        parts.append(box(f"post{x}", (0.14, 0.16, 0.85), (x, 0, top + 0.42), "wood_red", 0.03))
    axle = top + 0.7
    parts.append(rod("axle", 0.05, 0.95, (0.05, 0, axle), (0, math.radians(90), 0), "iron", 8))
    wheel_x = 0.48
    parts.append(rod("wheel", 0.36, 0.09, (wheel_x, 0, axle), (0, math.radians(90), 0), "wood", 16, 0.015))
    bpy.ops.mesh.primitive_torus_add(major_radius=0.36, minor_radius=0.035, major_segments=20, minor_segments=6,
                                     location=(wheel_x, 0, axle), rotation=(0, math.radians(90), 0))
    rim = bpy.context.active_object
    rim.name = "rim"
    parts.append(finish(rim, "iron", smooth=True))
    parts.append(rod("hub", 0.08, 0.14, (wheel_x + 0.02, 0, axle), (0, math.radians(90), 0), "brass", 10))
    # the handle: out from the rim, a grip parallel to the axle
    handle_y = 0.3
    parts.append(rod("arm", 0.03, 0.2, (wheel_x + 0.1, handle_y, axle + 0.12), (0, math.radians(90), 0), "iron", 8))
    parts.append(rod("grip", 0.055, 0.22, (wheel_x + 0.25, handle_y, axle + 0.12), (0, math.radians(90), 0), "red", 10))
    return parts


def bridge():
    """Planks across a chasm cell (4 x 4 units: the corridor runs along y, as a gate spans x), on two
    beams, with a post at each corner and a rope rail along each side"""
    parts = []
    length, width = 4.0, 3.3
    planks = 10
    pitch = length / planks
    for i in range(planks):
        y = -length / 2 + pitch * (i + 0.5)
        jitter = 0.05 * ((i * 7) % 3 - 1)              # not quite even, as laid by hand
        parts.append(box(f"plank{i}", (width + jitter, pitch - 0.05, 0.1), (jitter, y, -0.05), "wood" if i % 3 else "wood_red", 0.02))
    for x in (-1.15, 1.15):
        parts.append(box(f"beam{x}", (0.22, length, 0.22), (x, 0, -0.21), "wood_red", 0.03))
    for x in (-1.6, 1.6):
        for y in (-1.85, 1.85):
            parts.append(box(f"post{x}{y}", (0.16, 0.16, 1.05), (x, y, 0.42), "wood_red", 0.03))
        parts.append(rod(f"rail{x}", 0.035, 3.7, (x, 0, 0.82), (math.radians(90), 0, 0), "rope", 6))
        parts.append(rod(f"low{x}", 0.03, 3.7, (x, 0, 0.42), (math.radians(90), 0, 0), "rope", 6))
    return parts


def waystone():
    """A low round dais of stone, a ring of runes set in it, and six short standing stones about it"""
    parts = []
    bpy.ops.mesh.primitive_cylinder_add(vertices=24, radius=1.3, depth=0.2, location=(0, 0, 0.1))
    dais = bpy.context.active_object
    dais.name = "dais"
    parts.append(finish(dais, "stone", 0.04))
    bpy.ops.mesh.primitive_cylinder_add(vertices=24, radius=1.42, depth=0.08, location=(0, 0, 0.04))
    foot = bpy.context.active_object
    foot.name = "foot"
    parts.append(finish(foot, "stone_dark", 0.02))
    bpy.ops.mesh.primitive_torus_add(major_radius=0.85, minor_radius=0.05, major_segments=32, minor_segments=4, location=(0, 0, 0.2))
    ring = bpy.context.active_object
    ring.name = "ring"
    parts.append(finish(ring, "rune", smooth=True))
    parts.append(rod("heart", 0.28, 0.06, (0, 0, 0.21), (0, 0, 0), "rune", 6))
    for i in range(6):                                   # runes: short bars set around the ring
        angle = i * math.pi / 3 + math.pi / 6
        bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0.55 * math.cos(angle), 0.55 * math.sin(angle), 0.21), rotation=(0, 0, angle))
        glyph = bpy.context.active_object
        glyph.name = f"glyph{i}"
        glyph.scale = (0.32, 0.08, 0.05)
        parts.append(finish(glyph, "rune"))
    for i in range(6):
        angle = i * math.pi / 3
        height = 0.55 + 0.12 * (i % 2)
        stone = box(f"stone{i}", (0.22, 0.3, height), (1.15 * math.cos(angle), 1.15 * math.sin(angle), 0.2 + height / 2), "stone", 0.05)
        parts.append(stone)
    return parts


def export(parts, name, material):
    bpy.ops.object.select_all(action="DESELECT")
    for part in parts:
        part.data.materials.clear()
        part.data.materials.append(material)
        part.select_set(True)
    bpy.context.view_layer.objects.active = parts[0]
    bpy.ops.object.join()
    joined = bpy.context.active_object
    joined.name = name
    path = os.path.join(OUT, name + ".gltf")
    bpy.ops.export_scene.gltf(filepath=path, export_format="GLTF_SEPARATE", use_selection=True, export_yup=True,
                              export_apply=True, export_materials="EXPORT", export_image_format="NONE")
    # KayKit's own material and texture reference, so ours draw like the pack's
    reference = json.load(open(REFERENCE))
    model = json.load(open(path))
    for key in ("materials", "textures", "images", "samplers"):
        if key in reference:
            model[key] = reference[key]
        else:
            model.pop(key, None)
    for mesh in model["meshes"]:
        for primitive in mesh["primitives"]:
            primitive["material"] = 0
    model["asset"]["generator"] = "LegendsBelow Scripts/MakeProps.py (Blender)"
    with open(path, "w") as file:
        json.dump(model, file, indent=1)
    return joined


def preview(objects, path):
    """Three-quarter views side by side, as the game's camera sees them"""
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_WORKBENCH"
    scene.display.shading.light = "STUDIO"
    scene.display.shading.color_type = "TEXTURE"
    scene.render.resolution_x = 1600
    scene.render.resolution_y = 600
    scene.render.film_transparent = False
    widths = [obj.dimensions.x + 0.6 for obj in objects]
    x = -sum(widths) / 2
    for obj, w in zip(objects, widths):
        obj.location.x = x + w / 2
        x += w
    bpy.ops.mesh.primitive_plane_add(size=sum(widths) + 4, location=(0, 0, -0.3))
    floor = bpy.context.active_object
    floor.data.materials.append(objects[0].data.materials[0])
    paint(floor, "stone_dark")
    bpy.ops.object.camera_add(location=(6.0, -9.0, 7.0))
    camera = bpy.context.active_object
    camera.data.type = "ORTHO"
    camera.data.ortho_scale = sum(widths) * 0.85
    direction = (-camera.location.x, -camera.location.y, 0.7 - camera.location.z)
    from mathutils import Vector
    camera.rotation_euler = Vector(direction).to_track_quat("-Z", "Y").to_euler()
    scene.camera = camera
    scene.render.filepath = path
    bpy.ops.render.render(write_still=True)


clear_scene()
material = palette_material()
made = []
for name, build in (("lever_up", lambda: lever(False)), ("lever_down", lambda: lever(True)), ("crank", crank), ("bridge", bridge), ("waystone", waystone)):
    made.append(export(build(), name, material))
    print(f"wrote {name}.gltf")
if PREVIEW:
    preview(made, os.path.abspath(PREVIEW))
    print(f"preview {PREVIEW}")
