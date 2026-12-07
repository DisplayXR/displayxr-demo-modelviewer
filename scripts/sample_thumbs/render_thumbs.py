# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Render each glTF given on the command line with headless Blender, on a transparent
# background, for the Android browser's sample thumbnails (frame_thumbs.py then crops
# and squares them to 512 px). A model may carry a view: <model.glb>@azimuth,elevation[,rx]
# in degrees (rx: a turn about X first, for a model whose front is not glTF's +Z).
#
#   blender -b --factory-startup -P render_thumbs.py -- <out_dir> <model.glb>[@az,el] [...]
#
# The committed thumbnails (android/src/main/assets/thumbs/) were made with Blender 4.5:
#   render_thumbs.py -- raw android/src/main/assets/sample.glb@0,10 assets/Fox.glb@-55,15 \
#       assets/CesiumMan.glb@35,10 assets/BoxAnimated.glb@30,20 assets/AnimatedMorphCube.glb@30,20
#   python3 frame_thumbs.py raw android/src/main/assets/thumbs android/src/main/assets/*.glb
import bpy, sys, os, math
from mathutils import Vector

argv = sys.argv[sys.argv.index("--") + 1:]
out_dir, models = argv[0], argv[1:]
os.makedirs(out_dir, exist_ok=True)

def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)

def world_bbox(objs):
    lo = Vector((1e30, 1e30, 1e30)); hi = Vector((-1e30, -1e30, -1e30))
    for o in objs:
        if o.type != 'MESH':
            continue
        deps = bpy.context.evaluated_depsgraph_get()
        oe = o.evaluated_get(deps)
        me = oe.to_mesh()
        for v in me.vertices:
            p = oe.matrix_world @ v.co
            lo = Vector(map(min, lo, p)); hi = Vector(map(max, hi, p))
        oe.to_mesh_clear()
    return lo, hi

for spec in models:
    vals = list(map(float, spec.split('@')[1].split(','))) if '@' in spec else [30.0, 18.0]
    path = spec.split('@')[0]
    az, el = vals[0], vals[1]
    rx = vals[2] if len(vals) > 2 else 0.0
    reset()
    bpy.ops.import_scene.gltf(filepath=path)
    scene = bpy.context.scene
    if rx:
        from mathutils import Matrix
        R = Matrix.Rotation(math.radians(rx), 4, 'X')
        for o in scene.objects:
            if o.parent is None:
                o.matrix_world = R @ o.matrix_world
    # Rest at frame 0 of any animation, as the viewer's first frame.
    scene.frame_set(0)
    bpy.context.view_layer.update()
    objs = list(scene.objects)
    lo, hi = world_bbox(objs)
    c = (lo + hi) * 0.5
    size = hi - lo
    r = max(size.length * 0.5, 1e-4)

    cam_data = bpy.data.cameras.new("cam")
    cam_data.lens = 50
    cam = bpy.data.objects.new("cam", cam_data)
    scene.collection.objects.link(cam)
    # Three-quarter view from the front (glTF +Z front, Blender imports Y-up as Z-up, front = -Y).
    a, e = math.radians(az), math.radians(el)
    d = Vector((math.sin(a) * math.cos(e), -math.cos(a) * math.cos(e), math.sin(e))).normalized()
    fov = 2 * math.atan(18 / cam_data.lens)  # 36 mm sensor, square render
    dist = r / math.sin(fov / 2) * 1.6
    cam.location = c + d * dist
    cam.rotation_euler = (c - cam.location).to_track_quat('-Z', 'Y').to_euler()
    cam_data.clip_start = dist * 0.01
    cam_data.clip_end = dist * 10
    scene.camera = cam

    # Lighting: a key sun + soft world.
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", 'SUN'))
    sun.data.energy = 3.0
    sun.rotation_euler = (math.radians(50), math.radians(10), math.radians(30))
    scene.collection.objects.link(sun)
    world = bpy.data.worlds.new("w")
    world.use_nodes = True
    bg = next(n for n in world.node_tree.nodes if n.type == 'BACKGROUND')
    bg.inputs[0].default_value = (0.32, 0.34, 0.38, 1.0)
    bg.inputs[1].default_value = 1.0
    scene.world = world

    engines = [i.identifier for i in bpy.types.RenderSettings.bl_rna.properties["engine"].enum_items]
    scene.render.engine = 'BLENDER_EEVEE_NEXT' if 'BLENDER_EEVEE_NEXT' in engines else ('BLENDER_EEVEE' if 'BLENDER_EEVEE' in engines else engines[0])
    scene.render.resolution_x = 2048
    scene.render.resolution_y = 2048
    scene.render.resolution_percentage = 100
    scene.render.film_transparent = True
    scene.render.image_settings.file_format = 'PNG'
    scene.render.image_settings.color_mode = 'RGBA'
    try:
        scene.view_settings.view_transform = 'Standard'
    except TypeError:
        pass
    name = os.path.splitext(os.path.basename(path))[0]
    scene.render.filepath = os.path.join(out_dir, name + ".png")
    bpy.ops.render.render(write_still=True)
    print("THUMB", name, "center", tuple(c), "radius", r)
