# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Render each glTF given on the command line with headless Blender, on a transparent
# background, for the browser's sample thumbnails: two views per model, through the
# viewer's own rig, so the browser's 3D grid can show the thumbnail in depth.
# frame_thumbs.py then crops both views the same way and puts them on the backdrop wall.
# A model may carry a view: <model.glb>@azimuth,elevation[,rx] in degrees (rx: a turn about
# X first, for a model whose front is not glTF's +Z).
#
#   blender -b --factory-startup -P render_thumbs.py -- <out_dir> <model.glb>[@az,el] [...]
#
# Writes <out_dir>/<stem>_0.png and <stem>_1.png (view 0 = the left image, view 1 = the
# right) and <stem>.json (the rig, for frame_thumbs.py's wall).
#
# HOW THE DEPTH SCALES WITH THE TILE. A disparity stored as a fraction of the thumbnail's
# width stays that fraction at any tile size, so on screen it is that fraction of the
# tile: in pixels it scales linearly with the tile. A viewer D away sees an on-screen
# disparity s (uncrossed, metres) at depth z = D s / (IPD - s), about D s / IPD when s is
# small. So the perceived depth also scales about linearly with the tile: a tile a quarter
# of the panel's height shows the model a quarter of the size AND about a quarter of the
# depth, the same proportions as the viewer full screen (a uniform miniature). That is why
# the pair is rendered with the viewer's own rig on the crop: the tile needs no depth gain
# of its own, and the 3D grid draws authored pairs with no extra shift
# (dxr::browser::AuthoredDepth()). The approximation drifts only for large disparities,
# where depth grows faster than linearly; the samples stay under 6 % of the tile's width.
# Example, the tablet (panel 0.167 m tall, viewer at 0.5 m): a 300 px tile on a 1600 px
# panel is 0.031 m wide, so a 6 % disparity is 1.9 mm on screen and about 15 mm of depth.
#
# THE RIG:
# - The thumbnail's square is the canvas. The viewer frames a model to fill about 80 % of
#   its canvas (model_fit.h); frame_thumbs.py's crop (the silhouette + 18 %) is the same
#   framing, so the crop plays the canvas's part.
# - The viewer sits VIEW_DIST in front of a panel PANEL_H tall (the canvas's short side),
#   eyes IPD apart: the ratio that matters is VIEW_DIST / PANEL_H. The camera is put at
#   that many canvas widths from the display plane (the plane the crop spans), so the
#   thumbnail has the viewer's perspective.
# - The display plane is where the viewer puts it (model_orbit.h, ScreenPlaneShiftForTurn,
#   k = 1/3): a third of the model's reach along the view axis in front of the glass, two
#   thirds behind. The reach is the support of the box's half-extent ellipsoid along the
#   view axis, the box-framing form of the viewer's rule.
# - The two views are parallel cameras IPD x (plane distance / VIEW_DIST) apart, with
#   their frusta shifted to meet on the display plane (off-axis, as the runtime's Kooima
#   projection for a viewer centred on the canvas): no vertical disparity, zero disparity
#   on the plane. DEPTH_GAIN scales the separation (1 = the viewer's own depth).
# Env knobs (defaults in brackets): THUMB_IPD [0.063], THUMB_VIEW_DIST [0.5],
# THUMB_PANEL_H [0.167], THUMB_DEPTH_GAIN [1.0].
#
# The committed pairs (android/src/main/assets/thumbs/<stem>_2x1.png; the browser's 2D page
# shows the left half) were made with Blender 4.5 and the defaults:
#   render_thumbs.py -- raw android/src/main/assets/sample.glb@0,10 assets/Fox.glb@-55,15 \
#       assets/CesiumMan.glb@35,10 assets/BoxAnimated.glb@30,20 assets/AnimatedMorphCube.glb@30,20 \
#       assets/material_grid.glb@0,15
#   python3 frame_thumbs.py raw android/src/main/assets/thumbs android/src/main/assets/sample.glb \
#       assets/Fox.glb assets/CesiumMan.glb assets/BoxAnimated.glb assets/AnimatedMorphCube.glb \
#       assets/material_grid.glb
# The fetched samples (assets/remote_samples.json, in .sample-cache/ after
# `cmake -P scripts/fetch_samples.cmake`) were made the same way, Blender 4.5, the default view
# except the sneaker, whose file already carries its three-quarter turn and tilt (@0,0 shows
# it as the viewer opens it):
#   render_thumbs.py -- raw .sample-cache/red_sentinel_robot.glb .sample-cache/horse_head.glb \
#       .sample-cache/marble_bust.glb .sample-cache/monster_hunter_jagernaut.glb \
#       .sample-cache/sneaker.glb@0,0 .sample-cache/jetpack_cat.glb .sample-cache/sea_turtle.glb
#   python3 frame_thumbs.py raw android/src/main/assets/thumbs <the same seven .glb>
# material_grid is a desktop sample only; its pair rides in the same folder because every
# desktop build copies thumbs/ from there.
import bpy, sys, os, math, json
from mathutils import Vector, Matrix

# The viewer's rig: a viewer VIEW_DIST from a panel PANEL_H tall (the short side), eyes
# IPD apart. Defaults: a 12.4-inch 16:10 tablet held in landscape at half a metre.
IPD = float(os.environ.get('THUMB_IPD', '0.063'))
VIEW_DIST = float(os.environ.get('THUMB_VIEW_DIST', '0.5'))
PANEL_H = float(os.environ.get('THUMB_PANEL_H', '0.167'))
DEPTH_GAIN = float(os.environ.get('THUMB_DEPTH_GAIN', '1.0'))
PLANE_K = 1.0 / 3.0  # the share of the reach in front of the glass (model_orbit.h)
MARGIN = 1.18        # frame_thumbs.py's crop: the silhouette's larger side x this
RES = 2048
LENS = 50.0
SENSOR = 36.0

argv = sys.argv[sys.argv.index("--") + 1:]
out_dir, models = argv[0], argv[1:]
os.makedirs(out_dir, exist_ok=True)


def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)


def mesh_points(objs):
    pts = []
    deps = bpy.context.evaluated_depsgraph_get()
    for o in objs:
        # Only what renders: the glTF importer adds hidden helper meshes (a bone shape
        # icosphere on skinned models) that would throw the box off.
        if o.type != 'MESH' or o.hide_render or not o.visible_get():
            continue
        oe = o.evaluated_get(deps)
        me = oe.to_mesh()
        pts += [oe.matrix_world @ v.co for v in me.vertices]
        oe.to_mesh_clear()
    return pts


def project_extent(pts, origin, R, tan_half):
    """The points' bounding box on the image of a camera at `origin` with rotation R
    (columns: right, up, back), in fractions of the image width (square image)."""
    Rt = R.transposed()
    xs, ys = [], []
    for p in pts:
        q = Rt @ (p - origin)
        z = -q.z
        if z <= 1e-6:
            continue
        xs.append(q.x / (z * 2 * tan_half))
        ys.append(q.y / (z * 2 * tan_half))
    return min(xs), max(xs), min(ys), max(ys)


for spec in models:
    vals = list(map(float, spec.split('@')[1].split(','))) if '@' in spec else [30.0, 18.0]
    path = spec.split('@')[0]
    az, el = vals[0], vals[1]
    rx = vals[2] if len(vals) > 2 else 0.0
    reset()
    bpy.ops.import_scene.gltf(filepath=path)
    scene = bpy.context.scene
    if rx:
        Rx = Matrix.Rotation(math.radians(rx), 4, 'X')
        for o in scene.objects:
            if o.parent is None:
                o.matrix_world = Rx @ o.matrix_world
    # Rest at frame 0 of any animation, as the viewer's first frame.
    scene.frame_set(0)
    bpy.context.view_layer.update()
    pts = mesh_points(list(scene.objects))
    lo = Vector((min(p.x for p in pts), min(p.y for p in pts), min(p.z for p in pts)))
    hi = Vector((max(p.x for p in pts), max(p.y for p in pts), max(p.z for p in pts)))
    c = (lo + hi) * 0.5
    half = (hi - lo) * 0.5

    # Three-quarter view from the front (glTF +Z front, Blender imports Y-up as Z-up, front = -Y).
    a, e = math.radians(az), math.radians(el)
    d = Vector((math.sin(a) * math.cos(e), -math.cos(a) * math.cos(e), math.sin(e))).normalized()
    rot = (-d).to_track_quat('-Z', 'Y')
    R = rot.to_matrix()
    tan_half = (SENSOR / 2) / LENS
    # The model's reach along the view axis, and the display plane a third of it in front
    # of the pivot (the box centre).
    reach = math.sqrt((half.x * d.x) ** 2 + (half.y * d.y) ** 2 + (half.z * d.z) ** 2)
    ratio = VIEW_DIST / PANEL_H  # the viewer's distance in canvas heights

    # Place the camera so the display plane is `ratio` canvas widths away, the canvas being
    # the crop. The crop's size depends on where the camera is; a few rounds settle it.
    pivot_dist = 4.0 * max(half.length, 1e-4)
    for _ in range(6):
        cam_pos = c + d * pivot_dist
        x0, x1, y0, y1 = project_extent(pts, cam_pos, R, tan_half)
        crop = max(x1 - x0, y1 - y0) * MARGIN  # fraction of the render width
        plane_dist = pivot_dist - PLANE_K * reach
        canvas = crop * 2 * plane_dist * tan_half  # the crop's width on the display plane
        pivot_dist = ratio * canvas + PLANE_K * reach
    cam_pos = c + d * pivot_dist
    plane_dist = pivot_dist - PLANE_K * reach
    sep = IPD * plane_dist / VIEW_DIST * DEPTH_GAIN  # the viewer's eyes, at this scale
    frustum = 2 * plane_dist * tan_half                # the render's width on the plane
    right = R.col[0]

    # Lighting: a key sun + soft world (as the single-view thumbnails had).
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
    scene.render.resolution_x = RES
    scene.render.resolution_y = RES
    scene.render.resolution_percentage = 100
    scene.render.film_transparent = True
    scene.render.image_settings.file_format = 'PNG'
    scene.render.image_settings.color_mode = 'RGBA'
    try:
        scene.view_settings.view_transform = 'Standard'
    except TypeError:
        pass

    name = os.path.splitext(os.path.basename(path))[0]
    # View 0 (the left image) at -sep/2 along the camera's right axis, its frustum shifted
    # right by the same amount on the plane; view 1 the mirror.
    for view, side in ((0, -1.0), (1, 1.0)):
        cam_data = bpy.data.cameras.new("cam%d" % view)
        cam_data.lens = LENS
        cam_data.sensor_width = SENSOR
        cam_data.sensor_fit = 'HORIZONTAL'
        cam_data.shift_x = -side * (sep / 2) / frustum
        cam_data.clip_start = pivot_dist * 0.01
        cam_data.clip_end = pivot_dist * 10
        cam = bpy.data.objects.new("cam%d" % view, cam_data)
        scene.collection.objects.link(cam)
        cam.location = cam_pos + right * (side * sep / 2)
        cam.rotation_euler = rot.to_euler()
        scene.camera = cam
        scene.render.filepath = os.path.join(out_dir, "%s_%d.png" % (name, view))
        bpy.ops.render.render(write_still=True)

    # How far behind the plane the model reaches, in canvas widths (the wall stays behind it).
    canvas = crop * frustum
    rig = {
        'ipd': IPD, 'view_dist': VIEW_DIST, 'panel_h': PANEL_H, 'depth_gain': DEPTH_GAIN,
        'plane_k': PLANE_K, 'res': RES, 'tan_half': tan_half,
        'plane_dist': plane_dist, 'separation': sep, 'frustum': frustum, 'canvas': canvas,
        'reach': reach, 'rear': (1.0 + PLANE_K) * reach / canvas, 'front': (1.0 - PLANE_K) * reach / canvas,
    }
    with open(os.path.join(out_dir, name + ".json"), "w") as f:
        json.dump(rig, f, indent=1)
    print("THUMB", name, "plane %.4f" % plane_dist, "sep %.5f" % sep, "canvas %.4f" % canvas,
          "front %.3f rear %.3f canvas widths" % (rig['front'], rig['rear']))
