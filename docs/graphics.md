# Graphics back end notes

The renderer is an **OpenGL 3.3 core profile** back end behind a GX front end that runs
vertex decoding, transform, lighting and texgen on the CPU, and generates one fragment
shader per TEV configuration. On macOS the system framework is linked directly; elsewhere a
vendored glad loader resolves the entry points.

## Threads

Four threads share a frame, besides the renderer's:

- **The guest** runs the game, and skims the GX command stream as the game writes it
  (`gx::skim`, `gx/cmd.cpp`): it walks the commands, copies each complete one into a queue
  with display lists inlined (a run of commands at a time, up to a display list call or a
  sync, since an append per command was most of the skim's own time), and keeps the frame
  protocol itself. At a draw-done it waits
  for the front end to catch up and then raises the signal, at the same guest instruction
  as when everything ran inline, so replays stay exact. A PE token is raised at once, and
  the wait moves to where the game reads the token register: what a token promises is
  only that the GPU has got that far by the time the game looks. It also counts frames at
  the display copy, which scripted input and the guest checks key on.

  A game that sets a token after every skinned model and reads it back straight away still
  waits at each read for the front end to decode everything drawn before it, which by
  then is the whole world. Two things cut that. The guest hands commands over in 4 KB
  chunks rather than 64 KB, so the front end has usually started on what is waited for
  (and each side wakes the other only when it is asleep: a notify per chunk was a futex
  syscall each time on Android). And a game can turn on draw-sync lag
  (`gx::set_draw_sync_lag`): a token read returns the latest token issued before the last
  frame boundary -- a GPU a frame behind, as real hardware usually is -- which the front end
  has nearly always passed, so the read does not wait; a game that reads one over and over
  without issuing another is waiting for the GPU to free something, and after eight reads
  gets the latest. Both are functions of what the guest did, so replays stay exact.
  A game that sends one token at the end of a frame, reuses nothing because of it and waits for
  a draw-done before it sends the next frame can turn the wait off instead
  (`gx::set_draw_sync_wait`): the read returns the same value at once, and the front end decodes
  the frame while the game works on the next one, as the GPU does.
  A hook of such a game that writes memory the frame may still read calls `gx::wait_draw_sync()`
  first. `GCN_GX_TOKEN_EAGER=1` waits at every token as before; `GCN_GX_TOKEN_LAG=0` or `1` and
  `GCN_GX_TOKEN_WAIT=0` or `1` override the game. `GCN_STALLS=1` prints how long each thread
  waits on the others.
- **The front end** (`gx/fifo.cpp`) runs `gx::process` on the queue: register loads,
  vertex decoding, pixel-state snapshots, textures. Vertex arrays and textures are read when
  it reaches the draw, as the hardware reads them.
- **Two transform workers** (`XfDraw` in `gx/xf.cpp`) transform and light each submitted
  frame from per-draw snapshots of the XF state, copied a sixteen-word block at a time as
  it changes. They take the frame's draws 128 at a time from a shared counter
  (`XfShare`): split into equal shares of vertices, one per thread, a frame of lit, skinned
  models beside plain ones gave one share two and a half times the other's work. On Linux
  and Android they run at a lower priority than the other threads (`GCN_WORKER_NICE`, 5 by
  default): a headset gives an app three cores, and in a heavy scene the guest, which sets
  the pace, spent 90-190 ms of each second runnable and waiting while the transform held
  its core. With the workers at nice 5 that was 45-110 ms and the scene a frame a second
  faster; the guest also contends with the frame loop and the front end. Batches reach the renderer through their queue in the order they were
  made, including a batch with nothing to transform (a copy alone): handed to the renderer
  directly, such a batch overtook the pass before it, still in the queue, and a game that
  clears a strip of the EFB with a copy between its two half-frame passes had the strip
  cleared a pass early -- a band of the last pass's pixels across the middle of the frame. A draw's plan -- texgens, channels -- and the cached matrices and lights are
  kept while the snapshot they came from is the same one, since a room's display lists are
  thousands of four-vertex draws under one set of registers.

**Latency.** Each queue between the threads fills when the stage after it is the slow one,
and the picture is then as many frames behind the guest -- and behind the sound, which
follows the guest -- as the queues hold. The front end's was bounded only at 8 MB, which
is dozens of frames of a light scene, and the render queue held eight: a map screen whose
renderer was the slow stage trailed the controls by most of a second. Now the guest may be
one frame ahead of the front end (`kFeMaxFrames`, waited for at the end of a frame), the
transform holds one frame and the render queue one: three frames from guest to screen at
worst, at the frame rate two of each gave. `GCN_STALLS` prints the figure.

Because the front end reads vertex arrays and textures when it gets to them, what it reads
of memory the guest rewrites every frame depends on how far behind the guest it is. Frames
are byte-identical run to run, but a change to the pipeline's timing can move a handful
of pixels where such data is drawn: a first-person game's HUD and visor edges moved by up
to 61 of 255 at a few hundred pixels when the transform got faster, and matched exactly
with the front end inline (`GCN_GX_SYNC=1`) either way.

`GCN_GX_SYNC=1` runs
the front end inline on the guest thread again, `GCN_XF_SYNC=1` the transform; the
diagnostics that read transformed vertices early select the latter themselves.

Stores to the write-gather pipe's address are appended to its line buffer inline in the
generated code (`gp_store32`, `gp_store16` and `gp_store8` in `recomp.h`) rather than
through the MMIO decode; a game's CPU skinning stores every vertex that way, and a
particle system every draw's opcode, count and indices.

Each 32-byte line then goes through `gp_flush32`, which is per line rather than per
command because when the guest sees a sync (a token, a draw-done, the CP's pointers and
interrupts) has to stay exactly where it was. A scene of rain and fire measured 30,000
lines a frame, nearly half of them into the game's own buffers with the pipe redirected. So
the per-line path is kept short where that is exact by construction:

- **A command still arriving is not parsed again.** `skim` reports the whole length of a
  command it stopped short of, and `cp_feed` appends lines to it without calling the parser
  until that many bytes are there (`g_pending_need`). About two thirds of the lines that land on
  a partial command in that scene were skipped this way.
- **A redirected pipe skips the drain.** While the CPU is unlinked from the GP's FIFO, the
  CP's write pointer cannot move, so after a drain that read everything (`g_cp_settled`,
  cleared by any CP register write) another drain would find nothing and rewrite every
  register with what it already holds.

The tempting larger step, draining every N lines instead of every line, is not exact: a
sync in the stream raises its interrupt at the line that carries it, and the guest takes
it at its next backward branch, so a drain made later delivers it later. Earlier attempts
to drain at other points broke games' frame protocols outright (see `gp_flush_partial`).

On the front end, `decode_vertex` used to copy each vertex's normal into the "last normal"
the transform unit keeps for vertices without one. The reader had just stored those floats
one at a time, and the wider load that copied them could not be forwarded from those
stores, so the core waited for them to land: a tenth of the front end's time in that
scene. The copy is now made once at the end of each draw (`g_last_nrm`), which is the same
thing, since a draw's layout either carries normals or does not.

**Guest memory at a fixed address.** On Android the 1 GB guest reservation is mapped at
`GCN_MEM_BASE` (0x2000000000), and the generated code adds that constant rather than
loading `g_mem`: compiled without strict aliasing, it had to reload the pointer after every
store. That made 6% of the guest thread's time in a heavy room and under 1% in a
particle-bound cutscene. `mem_init` stops with a message if the address is taken. Other
platforms keep the variable, but the generated code declares it const (`GCN_GENERATED_CODE`):
`mem_init` sets it once, before any guest code runs, so a store does not make it load again.

## Shader cache

Each TEV configuration is compiled the first time a draw uses it, mid-frame. Every key
compiled is appended to `saves/shaders.bin`, and the next run builds all of them before the
game boots. Deleting the file is always safe. The startup line reports what happened:

```
[shaders] 29 programs from cache (0 from binaries, 29 compiled, 0 of them from the game's key list) in 44 ms
```

The header holds a version and the size of `ShaderKey`; bump `kShaderKeyVersion`
(`shadergen.h`, until 2026-10-19 `kCacheVersion` in `render_gl.cpp`) whenever a record's
layout or a key field's meaning changes (a new field changes the size by itself). A
file with any other header is replaced (`[shaders] replacing unrecognised cache`). It used
to be only skipped. The programs compiled after that were then appended behind the old
header, so the file was skipped on every later run as well. From the version bump on
2026-10-12 to 2026-10-13, every run compiled every program in the middle of play, about a
thousand of them at 15-40 ms each on a Quest 3, while the file grew to 60 MB that nothing
read. If the startup line is missing, look for that message.

**Keys are canonical** (`canonicalize_shader_key`): everything `gen_pixel_shader` does not
read is cleared before a key is used -- the order of stages past the last, swap tables no
stage refers to, an indirect command's matrix and format where no indirect stage stands
behind it, the comparisons of an alpha test that always passes (always AND always, always
OR anything, and the rest). The registers keep whatever a game last wrote to those parts, and
keyed raw a game that sets up only the stages it uses gets a program per leftover: one
cache had 23,673 programs for 2,193 distinct keys (2,108 distinct sources), took 47 s to
restore from binaries on a Quest 3 and held 133 MB. Keys read from an older file are made
canonical too, and duplicates dropped, so the file shrinks on its next rewrite without a
version bump: a canonical key generates the same source as the raw one, so a stored
binary's source hash still matches. That equality is the invariant to keep when the
generator starts reading a new field -- clear nothing it reads. A check over a cache file
(generate each key raw and canonical, compare) is how it was established; the step that
also lowered `num_texgens` to the coordinates used was dropped because it changed dead
declarations in the source.

**Some state is a uniform rather than a key**, because a game changes it with the scene and
each change otherwise built every program on screen again, with nothing drawn differently:

- *Fog*, all of it -- whether there is any, its function and its projection (`u_fogmode`).
  Every program carries the fog code behind a branch on it. Keyed, a room whose fog came
  and went, or changed from linear to exponential, rebuilt each program in view.
- *The konstant each stage reads* (`u_kstage`, from `stage_konsts`), rather than its
  selector. A game sets the selectors per material and leaves a stage's as it was when
  the stage reads no konstant, and one object's program came in five variants that drew
  alike.

Over two sessions on a headset these took 494 programs built to 160. Fog in every program
moved some polygon-edge pixels by a few levels on macOS's GL against the build before, in
scenes with no fog at all: painting the fogged pixels a solid colour instead left the
frames identical, so it is the fog depth becoming an input every program reads, not the
fog being drawn.

**A game ships its keys** (`SHADER_KEYS` in `gcn_add_game`), so a fresh install compiles
what a play-through needs before the game starts rather than in the middle of play. The
list is the keys alone -- `kShaderKeysMagic`, `kShaderKeyFormat`, then each canonical key
once, in the order first seen -- since a binary belongs to one driver. `tools/shader_keys`
(the `shader_keys` target of a desktop build, or built with the NDK's clang and run on the
headset over adb) makes one from any number of caches and earlier lists: `shader_keys
OUT.bin IN.bin...`. The build embeds it in a generated source that hands it to
`render_set_shader_keys` from a static initializer. At load, the keys the cache file lacks
are compiled after the file's own records, counted in the same progress, and the file is
rewritten with their binaries, so the next start restores them with the rest. The list is
used only where the GL stores program binaries: elsewhere (desktop GL, whose loader stops
at 3.3) it would be compiled again on every start. A list in another format is not read,
and says so (`the game's key list is in another format`); a version bump retires it with
the caches, and the next one is made from caches written after the bump.

The headset's progress panel says which kind of start it is: "Compiling shaders... (first
time startup only)" when the cache holds no binaries this driver will take
(`render_shader_cache_compiling`: no file, another driver, or binaries of sources that
have since changed, judged by the first record), "Loading shaders..." otherwise. The text
is a 5x7 font drawn with scissored clears like the bar, with glyphs only for the characters
those two lines use.

So many resident programs also slowed every texture the driver allocated. Texture uploads
on ES now go through immutable storage (`glTexStorage2D`) and one pixel unpack buffer per
batch; with the 23,673 programs loaded that took a batch of 47 new textures (5.7 MB) from
390-580 ms to 255 ms, and the first draw from them from about 100 ms to 2. With the 2,193
the same batch took 30-40 ms, and one of 87 (12.4 MB) 54-62 ms against 460 at first.

## Stereo scaffolding

`gx/render_gl.cpp` and `gx/shadergen.cpp` carry the stereo machinery: `render_execute_eye`,
the theater/stereo morph, the world-pitch rotation, and the eye grab/refraction handling. The
desktop frontend runs it through `--eye`. Where the eye stands beyond the game's camera is the
game's business: `render_set_eye_hook` takes a per-frame callback that returns a view
transform, a HUD transform and the draws to leave out, and a game project installs it.
Nothing here knows what the game is.

An eye takes a copy of the whole displayed frame for the game compositing its finished
picture, so it substitutes a grab of its own for it and does not count it as ending an
off-screen pass (`is_fullscreen_copy`). A copy of *depth* is never that, whatever its size:
a grab is of colour. A game that renders its flashlight's shadow map at the screen's size,
from the light, and copies it out as depth with a clear had that pass replayed from each
eye and the eye's colour grab sampled as the map, which lit everything the light fell on a
solid yellow. Depth copies are now render targets like any other: a clearing one ends an
off-screen pass, which the flat pass draws once and the eyes sample.

A clearing copy ends an off-screen pass only if the pass drew inside the rect it copies
(each draw's viewport within its scissor; `draw_inside_rect`). GX clears only that rect, so
a game can lift a small piece of the finished scene -- around a light, to draw its glow
there -- clear it, and leave the rest of the frame standing. Until 2026-10-20 any clearing
copy smaller than the screen ended a pass, and in a room that did this every frame the
whole world and everything in front of it were left out of the eyes: the eyes showed the
HUD on black while the flat frame was whole.

`render_set_frame_hook` is the other half: a game's look at every batch the renderer is given,
flat or stereo, before anything is drawn from it and before the eye hook, with the off-screen
passes marked. A game that follows something on screen in every view -- its player's vehicle,
for motion telemetry -- does its finding there, and its eye hook can then hand back what the
frame hook already worked out for the same batch. `render_first_person()` tells the frame
hook whether the eye will want it.

**A camera the game turns after the head.** A game that turns its own camera to follow the
viewer's gaze -- so that what the head looks at is on the game's screen, where its targeting
and its 2D overlays reach -- would turn the world under the viewer by the same amount. It says
how far it turned, from the guest thread, with `set_view_turn` (`render.h`): a quaternion in
the eyes' frame. The turn is pinned to where the guest has got in the command stream: the
guest hands over what it has gathered, queues the turn at that position (`g_turns` in
`fifo.cpp`), and the front end applies it as it reaches that chunk (`view_turn_reached` in
`xf.cpp`), into the batch it is building and every one after (`Batch::view_turn`). The first
version applied it on the guest thread, straight into the front end's batch; but the front
end runs up to a frame behind on a thread of its own, so the turn landed on whichever batch
it happened to be building, and now and then a frame of the world was drawn a frame's turn
off -- a single-frame jolt of the world while the camera moved, the HUD unaffected. Found by
replaying a headset session with the eye held still and measuring each frame's shift
against the last. `render_execute_eye` draws each eye through the frontend's view times that
turn (`apply_view_turn`): the world stays where the viewer saw it, and everything the game
places about its camera -- the HUD frame, view-space draws, the sky -- turns with the camera.
The frontends are untouched; the poses they publish (`vr::hand_pose`, `vr::eye_views`) stay
in the unturned frame, and a game takes the turn off them before setting them against its
camera. The morph between the panel and the eyes takes the turn at its panel end too, so a
game keeps it at the identity outside the view it turns.

A game's eye filter (`render_set_eye_filter`, `EyeFilter` in `render.h`) can call a draw
`EyeFlat`: a 3D model the game composes into its 2D picture -- a character's face in a
window of the HUD -- drawn with a frustum of its own into a viewport the size of that
window. Its positions are in a little scene of its own, so an eye that took it for world
geometry floated it at that scene's depth, out of step with the HUD frame around it, and
uncomfortable to look at. An `EyeFlat` draw is painted on the HUD frame instead, through its
own projection and then its viewport, which is exactly where the flat frame puts it
(`u_vr` 5), clipped to that viewport by the four clip planes the morph uses (an eye's
target has no viewport to bound it), and depth-tested by the depth the game's own projection
gives it, so its parts hide one another as on the screen. The eye's depth buffer is cleared
before the first of them: they sort among themselves, in front of everything, as the HUD
does. `EyeDrawFacts` carries the viewport's rectangle for a filter to tell them by. A model
the game draws through an orthographic projection instead -- a face reflected on a visor --
can be called `EyeFlat` too. It went on the HUD frame anyway, as every ortho draw does, but
there with no depth test, so its parts lay in the order they were drawn: eyes drawn after a
face showed through it. Until 2026-10-15 `EyeFlat` applied only to a perspective draw.

`EyeScreen` is mainly for an orthographic draw over the whole picture: a film on a visor or a lens
(steam, rain, a flash). On the HUD frame such a draw is a panel at the HUD's distance and
size, and its edges show. An `EyeScreen` draw goes on the HUD frame's path (`u_vr` 2, no
depth test), but its matrix maps the game's clip space straight onto the eye's, with no view
or frame between them. It covers the eye's whole field, fixed to the head, enlarged by
`kEyeScreenOverscan` (1.1) so that its edges are out of sight. The cost is magnification:
the game's 4:3 picture is stretched over a field several times as wide, so a film's texture
reads coarser than on a television. The draw log names its layer `eye-screen`. In the morph
between theater and stereo it goes from the panel to that placement, blended in the eye's clip
space (`MorphKind::Screen`), and not to the HUD frame like other 2D draws. Since 2026-10-19
a perspective draw can be called `EyeScreen` too: an effect a game hangs just in front of
its camera so that it stays on one place of the picture -- drops or splashes on a visor.
In the world it stays where the camera faces, and a head turned away from the camera sees
it slide the other way; through the same matrix (the game's projection, then its frame
onto the eye's) it lands where the game's picture has it, fixed to the head. A filter can tell
such a film by `EyeDrawFacts`' clip box and `clip_area`. The box alone also catches an
outline drawn into a whole-screen viewport, and a mesh of letterbox bars whose box is the
whole picture.

`EyeFrameScreen` (2026-10-20) is for a draw over the whole picture whose inside has to line
up with the game's other 2D elements: a filter with a hole cut for a window the game draws
on top of it, or a tint over that window's rect. Across the eye, the hole is where the eye's
field puts the window's rect, which is not where the HUD frame puts the window -- the field
is far wider than the frame -- and the two did not line up, nor did either eye's agree with
the other's. Such a draw goes on the HUD frame like the window (`u_vr` 6), and a vertex on the
picture's edge, as the game's own projection says, is taken `kFrameScreenReach` (40) times
out along the frame's plane: the inside sits where the frame puts it and the outside still
covers the view, with no edge in sight. The layer is `hud-frame(screen)`. Only the axis on
the edge moves: at first both did, and a band above a window, whose corner is on the left
edge at the window's top, went out of sight with its inner edge, while the bands beside it
were stretched into slanting wedges. Texture coordinates go out with their vertex (`u_uvgrad`
in the vertex shader): a full-screen quad has every corner on the edge, and moved without its
coordinates its texture -- a filter's scan lines -- was stretched forty times over and gone.
The renderer fits each coordinate's gradient over the game's clip x and y from the state's
triangles that touch the edge (`fit_uv_gradients`), each exactly, and keeps it where they
agree; a draw's triangles inside the picture, a window's rect among them, never move and
are not asked. `GCN_EYELOG=1` prints the fits. When the frame has a facing panel (`EyeFacing`), the
inner vertices -- the window's hole, a tint over it -- go onto the frame as the panel turns
it, about the centre of the facing draws' box, so that they stay on a window that faces the
viewer; the edge vertices stay on the flat frame, whose plane the eye faces, since on a
turned plane taken that far out they would pass behind the eye.

`EyeRestore` is for a cut-away: a game copies part of the frame (no clear), draws
something, then draws the copy back over the rect it came from, orthographically, at a
chosen depth with a depth test, so that whatever it drew since nearer than that depth is
replaced by the scene that was behind it. On the HUD frame that is a flat picture of the
flat view hanging in the air. Instead the eye grabs its own target where the game copies
(`g_restore_grab`, taken at the copy command itself, since the draws between the copy and
the put-back are the ones to cut), and draws the quad across its whole field (its clip
box stretched to the overscanned field, as `EyeScreen` does), sampling the grab at each
fragment's own position. The grab is what lies under every fragment, so outside what was
drawn since the copy the quad changes nothing, and the cut follows the thing cut wherever
the eye sees it, not the rect the flat view copied. Its depth is the game's in its band,
`b.x + b.y * z` folded into the matrix (an ortho clip w is 1), the same depth a foreground
layer writes under `u_vr` 4, and it keeps the game's depth test and write. That comparison
is only meaningful against draws in a foreground layer; mid-morph (`u_vr` 3 writes the
eye's depth) the draw is left out. The draw log names its layer `eye-restore`.

`EyeFacing` is for an orthographic panel a game moves about its picture by translating
its projection: a window that follows a pointer or, in a headset, the gaze. The HUD frame
is a flat plane fixed to the camera, so such a panel well off the frame's centre is seen
at a slant, a trapezoid. An `EyeFacing` draw goes back to the frame's centre (the
projection's translation, which is where it puts the panel's origin in clip space, is
taken off) and is painted on the HUD frame turned about the camera, yaw then pitch with no
roll, from the direction of the frame's centre to the direction of that point
(`facing_frame`): the same place, as far off as the frame's centre, square on to the
viewer. The draw log names its layer `hud-frame(facing)`.

`EyeLateObject` is for a marker a game draws into its world and then covers with a 2D
window that magnifies a copy of the picture around it, as a scanner's or a scope's window
does. On the screen the copy holds the marker, magnified. In an eye the window, on the HUD
frame and drawn without a depth test, covers the eye's own marker, and the copy is of the
flat view, magnified about a point the flat view chose, so the marker in it is somewhere
else or out of the window altogether. Every draw sharing a position matrix with one so
called (as `EyeHideObject` finds a model's other parts) is left out of the flat pass that
feeds the copies, through `g_hide`, and drawn by each eye after everything else in the
frame (`g_late`), with its own depth state against the depth the eye has written: still
hidden behind what stands in front of it, over the window. A frame that also has an
`EyeFlat` draw has had its depth cleared by then, so there the markers lose their
occlusion by the world.

A late object whose origin the game projects inside the box of the frame's facing panels
(`EyeFacing`, the window) is drawn on the panel's plane (`late_panel_view`): scaled about
the viewer, so the same direction and angular size, at the panel's depth. The draw log
names it `late(at-panel)`. Inside the window it reads as part of the window; left at its
own distance it was seen through the window's outline but metres behind it, which is hard
on the eyes. Any other late object is drawn at its modelled distance whatever its band, as
`EyeTrueScale` is (`true-scale`): a game may draw the reticle round the thing a scanner
marks in a band its foreground layer scales towards the camera, only to have it drawn over
everything, and scaled it stood at half the marker's distance.

A filter tells draws apart by what their state says, and that is not always enough: a
texture's content hash, stable for most textures, can differ from one run to the next for
one the game writes as it goes. So a game can also tag its draws by where they come from
(`set_draw_tag` in `render.h`, `PixelState::tag`): on entering one of its functions and on
leaving it, from the guest thread. The tag is pinned to the command stream as a view turn
is (the same queue, `g_turns` in `fifo.cpp`), so the front end, however far behind,
applies it to the states it takes from the draws written after it. It is as exact as the
stream: up to 31 bytes the game wrote before the call can still be in the gather pipe and
reach the front end after the change, so a tag is best changed where some state has been
written since the last draw it should not cover.

`EyeTrueScale` is for a perspective draw in a scaled layer's band (the foreground's or
the HUD's, "Depth bands in an eye") that is placed in the world all the same: a reticle
out where the aim is, a marker on a target, put in a near band only so that nothing in the
world hides it. The layer's scale towards the camera brought it to a fraction of its
distance, in front of what it marks, and the eyes could not fuse the two. It is drawn at
its modelled distance and keeps the band's depth. The draw log names its layer
`true-scale`.

**Post-process passes over the whole frame.** A game can copy the whole frame and draw it
straight back over the screen through a filter, orthographically: false colour, say. In an
eye the copy's lookups are taken over by the eye's grab as for any whole-frame copy, but on
the HUD frame the quad is a smaller picture hanging in front of the view. A game's filter
calls such a draw `EyeScreen`, which puts it across the eye; since the grab is sampled at
each fragment's own position, what it filters is this eye's frame. Two more things follow
from such a pass:

- A frame can copy the whole frame more than once, each copy a later state of it (a filter,
  then more drawn over the filtered frame, then a second copy and filter). The eye grabs at
  the first draw that samples a whole-frame copy, and again at the first such draw after
  every later whole-frame copy. With one grab a frame, the second filter read the frame as
  it was before the second pass drew.
- The grab is the eye's colour, while the game's copy was converted from it, as intensity
  for one. A substituted lookup is converted the same way in the shader (`EfbConv` in
  `shadergen.h`: I4 with its truncation to four bits, I8, IA), so a filter that indexes a
  palette by the copy's intensity gets the index the copy would have given. So is a copy of
  one channel or two (A8, R4, R8, G8, B8, RG8, GB8, and RGB565's opaque alpha), as
  `kCopyFS` makes them. Until 2026-10-20 only the intensity copies were: a game that draws
  object ids into the frame's alpha, copies the whole frame as A8 and draws it back through
  a palette to colour what it marked (a scanner's view) had the eye's colour index the
  palette instead, and each eye a different noise of colour over the whole view, which
  the eyes could not fuse. The eye's own alpha holds the ids, since it replays the draws
  that write them.

## PC VR: OpenXR on desktop GL

`openxr/xr_frontend.cpp` is the OpenXR frontend for every platform; `openxr/xr_desktop.cpp`
binds it to the SDL window's WGL context through `XR_KHR_opengl_enable` (`--vr`), and
`android/openxr_main.cpp` to EGL. A runtime may want a newer context than the renderer does
(Meta's PC runtime wants 4.0, and a driver asked for 3.3 gives exactly 3.3), so the desktop
asks for the newest core profile from 4.6 down and falls back to the renderer's minimum.
Three things differ from GL ES, and each is confined to
`#ifdef GCN_GL_ES` in the frontend or the renderer:

- **The swapchain is sRGB.** The renderer writes the game's gamma-encoded colour. A runtime
  takes a linear format at its word and encodes it again, which washes the picture out, on a
  PC runtime and on a standalone headset alike (the Quest build was given `GL_RGBA8` and was
  too bright from its first build to 2026-10-11; the PC port, compared against the game's own
  window with Meta's `OculusMirror.exe`, is what showed it). So both ask for `GL_SRGB8_ALPHA8`
  first and write it with the encode off, which stores the colour unchanged for the compositor
  to decode as sRGB. On desktop GL that is `GL_FRAMEBUFFER_SRGB`, off by default. On GL ES
  writes to an sRGB image are always encoded unless `EXT_sRGB_write_control` is there to turn
  it off (`glDisable(GL_FRAMEBUFFER_SRGB_EXT)`, in `create_swapchains`, which then clears a
  scratch sRGB target to mid-grey and logs what it reads back: 128 stored as it is, 188
  encoded); without the extension the linear format is taken. The eyes draw straight into the
  swapchain images on ES, and ES refuses `glCopyTexSubImage2D` between an sRGB attachment and
  a linear texture, so the renderer's eye grabs (`grab_eye`) take the encoding of the target
  they copy from and, when sRGB, are read without decoding (`EXT_texture_sRGB_decode`): the
  water and the spray see the same values either way. `GCN_XR_SRGB=0` takes `GL_RGBA8` on
  either platform, to compare the two in a headset.
- **The eyes draw into a target of their own.** There is no
  `GL_EXT_multisampled_render_to_texture` on the desktop, so an eye renders into a
  multisampled RGBA8 renderbuffer (`msaa` samples), is resolved into an RGBA8 texture, and is
  then blitted into the swapchain image. The resolve has its own stop because a multisampled
  blit may not change format, and the swapchain's is sRGB.
- **The eye grab resolves.** The water and the spray copy the eye's own image mid-frame
  (`grab_eye`). `glCopyTexSubImage2D` cannot read a multisampled framebuffer, so on the desktop
  a multisampled target is blitted into the grab texture instead. (On GL ES the copy resolves
  the render-to-texture samples itself.)

The loader is Khronos' OpenXR-SDK at the same release as the Android AAR, fetched as source by
CMake and linked statically (`GCN_OPENXR`, on by default on Windows), so the executable finds
the system's active runtime with nothing beside it. On the machine this was written on,
SteamVR, Virtual Desktop and NVIDIA CloudXR all offered `XR_KHR_opengl_enable`. The
OpenXR-MotionCompensation layer draws its own overlay only into D3D11 and D3D12 sessions, so
with GL that overlay is missing; whether its compensation still works with GL is untested.

## The theater panel as a stereo pair

A game's 2D views -- menus, maps, a third-person camera -- are drawn by the game as 3D
scenes with its own projection, so the theater panel can show them like a 3D film rather
than a photograph: `render_execute_stereo_pair` draws the flat frame twice, each pass with
every perspective draw seen from half the eyes' separation to one side of the game's
camera, and the headset frontend hangs the two images on the same panel as two quad layers
with `eyeVisibility` left and right (`theater_stereo` in vr.txt). Orthographic draws are
untouched and sit on the panel. A screen that reads badly as a pair can be drawn flat, one
image for both eyes: the game's `wants_panel_pair` hook (`runtime/vr_game.h`) is asked for
every panel frame, and the harness and the desktop's `GCN_THEATER_STEREO` follow it too.

The per-draw change is in the projection alone, because vertices arrive in the camera's view
space: moving the view by `e` shifts clip x by `-P00*e` (P's translation column), and a
shear of `e / halfw` per unit of depth (P's x-from-z term) brings a point back to where it
was at the depth `D = P00 * halfw`, where the frustum is as wide as the panel. So the panel
is a window: a point `D` out sits on it, nearer ones stand in front, and a point at infinity
has the eyes' own separation, whatever the panel's distance or the draw's field of view.
Each draw converges on its own `D`, which keeps a scene composed from several fields of view
consistent with how the flat frame composes it. A draw in the game's background band
(`render_set_depth_layers`) takes the shear alone, which gives every point the disparity of
infinity, as the eyes draw that band. Before, a planet modelled tens of units out kept its
modelled depth and looked short of infinity.

Two settings shape it. `panel_band` puts a perspective draw the game confines to a band
of the depth buffer no deeper than that on the panel itself, with no disparity, as a
film's subtitles are: a HUD layer drawn close in front of the camera would otherwise stand
in front of the panel. A draw with no band at all (a zero-width z range, depth off) is
left with its depth. `theater_depth` scales the separation the pair is drawn with: 1 is
true to the game's scale, less flattens everything towards the panel.

The second pass reuses the uploaded vertices and textures (`execute_batch`'s `again`) and
redoes the EFB copies from its own EFB, so a game that samples a copy of its own frame gets
each eye's. What it does not do is keep two EFBs: the second pass starts from the first's
leftovers, as the next frame would, and a game that relies on what the EFB held at the end
of the last frame sees the other eye's. Nothing seen so far does. A game that samples a copy
of its own frame *by screen position* -- a water reflection cut from the frame and mapped
back by where each vertex lands -- does suffer: the copy is remade for the second pass from
the shifted camera, but the mapping was computed by the game for its own, so the reflection
lands off; one game turned the pair off for that. Cost is a second flat pass,
about twice theater's; the eye path is not involved, so the panel keeps the compositor's
reprojection. `GCN_THEATER_STEREO=<metres>` runs it on the desktop and in the harness,
with the frame dumps in `_l`/`_r` pairs.

A frontend that gives its views different internal scales (`stereo_scale`, `theater_scale`)
changes the EFB's size on the first frame of the new view. `render_set_internal_scale`
blits the old contents into the new targets. A console frame starts from what the last
display copy left, not from a clear, so new targets left undefined meant the first frame
drew over garbage, and garbage depth fails every test. That frame's first pass came out
empty: when leaving stereo, the left image of the pair was black (or garbage) for one game
frame, and the right image was whole because the left pass's display copy had cleared the
EFB. EFB copies are still dropped at a change of scale, so a copy made before the change
and sampled after it is missing for a frame.


**What the panel leaves out.** The panel is the flat frame, so the game's eye filter has no
say over it, with one exception: a draw it calls `EyeHideEverywhere` is left out of the
panel too (`render_execute` and `render_execute_stereo_pair` ask the filter, where a
frontend has installed one, and hide those draws). That is for a stray draw that a
television never shows and a panel seen up close does -- a quad a pixel across at the
centre of the screen, drawn every frame, was a speck in the middle of every menu and map.

## What the render thread spends a stereo frame on

A stereo frame is the batch drawn three times: a flat pass into the EFB, then each eye
(`render_execute_eye`). The vertex buffer and the CPU transform are shared; what repeats is
the state applications and the draw calls, and on a mobile driver those are most of the
render thread. Three things keep them down, each with a switch that restores the old
behaviour for comparison:

- **The flat pass is trimmed** (`flat_pass_trim`). In stereo it exists only to produce the
  render-to-texture copies the eyes sample, since an eye never draws into the EFB and the
  picture the flat pass paints is never shown. So it stops after the last copy something
  will read: the off-screen passes (reflections, sprite sheets) are drawn in full, and the
  main scene only as far as a copy that is read as copied. A whole-frame copy or a
  spray-sized grab the eye substitutes its own grab for does not count as read; a copy with
  no reader this frame does, since a game may sample it in a later one. For a first-person
  game that is nearly the whole main scene left out. `GCN_EYE_FULLFLAT=1` draws it all.
  Eye frames in play are byte-identical with and without the trim; a cinematic's are
  not quite, a handful of pixels a frame off by up to three of 255, the same pixels every
  run, so something the full flat pass leaves behind still reaches the eye there. The
  uniform shadows are not it (the old apply path shows the same pixels) and nor are the
  copies, which are never left out. Not found yet; `GCN_EYE_FULLFLAT=1` is the control.
- **Uniforms are shadowed per program** (`UniformShadow`). A uniform keeps its value in its
  program across switches, so a group whose inputs match what that program already holds is
  not re-uploaded, whether or not the program just changed. Two generation counters say when
  a record is stale: one for the EFB scale, one for the pass and the eye's matrices.
  Before this every program switch re-uploaded a dozen groups. `GCN_APPLYSTATS=1` prints
  what each pass actually sent.
- **The texture and the sampler of a unit are bound separately**, since the texture changes
  at nearly every draw and the sampler almost never.
- **Face culling is tracked as GL has it, not as GX asks** (`g_gl_cull`). GL culls polygons
  only, so a line or a point leaves it alone; turning it off around every line made a 3D
  map that alternates filled faces with outlines toggle it 5,600 times a frame, a quarter
  of the render thread on a Quest 3 (9.4 ms a pass to 6.8). The point size likewise is sent
  only when a draw of points needs it.

The vertex buffer is uploaded once a frame and was, for a while, the largest single cost of
the render thread. A `GpuVertex` has room for eight texture coordinates of three floats,
124 bytes, and a draw uses about two: a frame of a hundred thousand vertices was twelve
megabytes through `glBufferData`, 5-7 ms of the render thread on a Quest 3. So the GPU is
given only each vertex's leading `packed_stride(n)` bytes, n the draw's texture coordinate
count (`Batch::packed`): one region of the buffer per count, each starting at a multiple of
its stride so that it can be indexed in vertices of that size, and a vertex array per
count over it (`g_vaos[set][n]`), with `glDrawElementsBaseVertex` and the command's
`base_vertex` to find the draw's vertices in its region. A coordinate past the count reads
the attribute's constant value, (0, 0, 1), which is what the transform writes into the
unused ones. The transform workers pack each vertex as they finish it, while it is in
cache (`layout_packed` lays the regions out first); `GCN_XF_SYNC` builds pack the whole
batch at the end. `Batch::verts` stays whole for the renderer's own CPU-side reads. The
same frame went from twelve megabytes to about four and the upload to about 0.5 ms --
more than the size alone accounts for, so the driver was also slow with the large buffer.
Frames are byte-identical.

And on GL ES the eye's depth attachment is invalidated at the end of each eye pass
(`glInvalidateFramebuffer`): on a tiled GPU a depth buffer left valid is written out of
tile memory to RAM, and at a headset's eye size with multisampling that is tens of
megabytes per eye per frame for a buffer nothing reads. `GCN_EYE_KEEPDEPTH=1` leaves it.

The next lever, not taken, is `GL_OVR_multiview2`: both eyes from one set of draw calls.

## Dynamic resolution

A console game's large translucent effects -- a burst of additive layers around the camera
-- are overdraw on every pixel they cover, which at 640x480 the console could afford. An eye
on a headset has twenty and more times the pixels, and such a burst can take the GPU from
a few milliseconds a frame to eighty. A GPU that falls behind holds up the frame loop, then
the threads feeding it, then the guest, which stops keeping real time: the game slows and
its sound runs dry. Halving the eyes' width and height took one such burst from 61 ms to
about 21: the cost is the pixels, so fewer pixels is the fix.

So the OpenXR frontend measures the eyes' GPU time every game frame (`EyeResolution` in
`openxr/xr_frontend.cpp`: timer queries, read a few frames late from a ring so that measuring
stalls nothing) and holds it under `gpu_budget_ms` (13 by default; 0 turns it off) by
drawing the eyes into a smaller part of each swapchain image, down to `min_eye_res` of each
side (0.5). The projection layer's `imageRect` tells the compositor how much of the image is
the eye, and it scales that up. Over budget, the size drops at once to what would have
fitted, taking the cost to go with the pixel count; it comes back 5% of a side at a time, at
most every 30 frames, and only while the larger size would fit with a margin. Sizes are
multiples of 16 texels, and `render_execute_eye` draws into the corner it is given; the
frame's clear still covers the whole image. A grab of the eye (`grab_eye`) reallocates its
texture when the size changes, which the coarse steps keep rare. The app's stats line
reports the eyes' GPU time and the resolution each second.

The flat pass and the eyes' fixed costs are in the measured time too, so the model is
rough; the feedback corrects it. The first frame or two of a burst are still drawn at the
old size, since the measurement is a few frames behind.

## The display's refresh rate

A console presents on its field rate, 59.94 Hz; a headset's display runs at its own, 72 Hz
by default on a Quest 3, so some game frames stay up for two display frames and the rest
for one, and whatever moves in the world judders twelve times a second while the head,
which the compositor reprojects, stays smooth. `display_hz` in vr.txt requests a rate
(`XR_FB_display_refresh_rate`): a rate in Hz, 0 for the runtime's default, -1 for the lowest
one offered that is a multiple of the field rate (120 on a Quest 3). It is 0 by default. At
120 Hz the frame loop, which takes a game frame only at a display frame, has 8.3 ms per
display frame, and a stereo frame that takes the render thread longer holds the next game
frame for a third display frame: a game that held 60 at 72 Hz ran at 40-48 in its heaviest
stretches. Even at 120 Hz only about half the game frames were held for exactly two display
frames, since the guest is paced by its own clock, not by the display's; pacing the guest
on the display's frame timing is what would make the cadence even.

## Texture lifetimes and EFB copies

**Who decides a texture is dead.** The front end decodes a texture when the game first
references it and never sends it again while its cache holds it; the renderer keeps the GL
texture. Each used to age textures on its own clock -- the front end by game frames since
the game last referenced it, the renderer by frames since a draw last bound it -- and they
disagree: in stereo, draws the trimmed flat pass and the eyes leave out reference textures
the renderer never binds. A texture could go from the renderer while the front end still
held it, and every draw from then on sampled nothing: HUD text drawn as black rectangles,
a little more of it as a session went on. Now only the front end decides
(`Batch::dead_textures`): what it evicts, and the variants it drops when the game rewrites
a texture, the renderer deletes a batch later. EFB copies' textures go the same way (see
"A copy lives as long as its memory" below).

**A copy keeps its id.** A copy's texture id is kept per (address, size, format), not per
address: a game that copies several targets of different sizes through one scratch buffer
every frame -- a reflection, then a depth copy of the scene, then a sliver of it -- had
each copy replace the last at that address, so every copy was new again the next frame
and the renderer allocated and later freed five GL textures a frame, a third of a stereo
flat pass. The lookup by address still resolves to the latest copy there; only the id a
repeated copy is given is remembered.

**Copies read back in another format.** An EFB copy is kept as RGBA and sampled as it is,
so the copy shader writes it as the format the game will read it back as. The two-channel
copies (RG8, GB8) are read as IA8 -- the first byte alpha, the second intensity -- and a
16-bit depth copy is RG8. The two-byte depth formats store the lower of their bytes first,
the reverse of the colour order: Z16 is (middle, top), Z16L (low, middle). A fog volume
indexes a ramp with two Z16 copies through indirect texturing, which takes its column from
the alpha and its row from the intensity, so the ramp's rows are the top byte and its
columns the middle. Written (top, middle), the lookup was transposed: the row became the
middle byte, and since the ramp climbs steeply in its last rows the fog lit up wherever
that byte neared 255, in bright one-pixel lines along contours of depth. The transposed
lookup, emulated from the dumped copies (`GCN_COPYDUMP`) and the ramp, saturated 273
pixels of a chunk where the frame had 253, and with the right order none; the swap removed
the lines. (An earlier fix had the bytes swapped the other
way, which removed coarser lines where the top byte changed, and left these.) Z16L is swapped
by the same rule, unverified by a game. Depth copies are also always sampled nearest (`GlTex::depth`): a filter averages
packed depths a byte at a time, and at a higher internal scale a full-screen quad no longer
lands on texel centres. `GCN_EYELOG` prints each copy's format and whether it is of depth.
A depth copy's coordinate is also snapped in the shader to the centre of the texel GX
would read (`u_texsnap`, set in `apply_state` for the maps holding one): a game reads such
a copy back with a quad whose coordinates run from texel centre to texel centre over
exactly as many pixels, which at internal scale 1 leaves the last row's coordinate within
1/256 of a texel edge, where the GPU's own subtexel rounding reads the next texel. A fog
volume drawn in horizontal chunks, each copied and read back that way, showed a faint line
along every chunk's edge at scale 1 and none at scale 2. The snap is from the arithmetic,
not yet from a frame of that game; it leaves every frame without depth copies unchanged.
The 24-bit depth the copy shader packs is clamped at 16777215: at the far plane the
rounding `z * 16777215 + 0.5` lands on 16777216 in single precision, whose top byte is 0,
so a cleared depth buffer copied as Z8 read as the nearest depth. A game that renders its
shadow casters into a cleared region from above, copies the depth as Z8 and then darkens
its ground wherever the copy is below 1.0 shadowed the whole ground.

**Copies read through a palette.** A game can copy the frame as intensity and then bind the
same memory as CI4 or CI8 with a TLUT loaded: each texel becomes an index and the palette
turns the picture into false colour. On hardware this is only memory read under another
format; here a copy stays on the GPU in the format it was copied in, and was sampled as it
was, grey. Now `texture_lookup`, finding a copy bound as CI4 over a 4-bit copy (I4, R4) or
CI8 over an 8-bit one, decodes the palette into a 16x1 or 256x1 texture
(`PixelState::tex_pal`), and the shader turns the copy's value into the index and fetches
the palette on unit 8+m (`ShaderKey::efb_pal_mask`). Any other pairing reorders texels
within a block and is still sampled as the copy. Palettes live by their contents and go
when idle, like decoded textures. With this, an I4 or I8 copy also reads back its intensity
in all four components, alpha included, as the formats do: the copy shader used to leave the
frame's alpha in it. The I4 copy also keeps only the top four bits of the 8-bit intensity,
which is the index a CI4 read takes. The verbose draw log prints each map's format, and for
a copy the format it was copied in and whether it is read through a palette
(`fmt7=8(copy 10 pal4)`).

**A copy lives as long as its memory.** A copy is never written to RAM, so one the texture
cache lets go of cannot be had again: the address decodes as whatever RAM holds there. The
cache used to drop copies idle for 240 frames, and the renderer aged their GL textures on
its own clock besides. A game can render a set of textures once -- the sixty frames of a
spinning menu emblem, made while the menu loads -- and show them long after, and they were
all gone before the first was drawn. Now an idle copy goes only when the RAM at its
destination has changed (the game has put something else there) or when more than 512 are
held, oldest first, which still bounds a game that copies dozens of sprites a frame to
rotating addresses. The front end then lists the copy's id with the decoded textures it lets
go of (`Batch::dead_textures`), and the renderer deletes it a batch later; it no longer ages
anything itself.

A change of internal scale (`render_set_internal_scale`, which a frontend makes as it moves
between theater and stereo) keeps the copies too, resampled to the new scale with the EFB.
It used to drop them, on the grounds that the next frame's copies would make them again. A
game that renders each racer's shadow from above once, as the race loads, and samples that
copy for the rest of the race never makes it again: from the switch to stereo every shadow
was a translucent grey square, the quad sampling a texture that was gone. The harness
reproduces the switch with `GCN_RESCALE` (diagnostics.md), and without it never showed the
fault. The XFBs a frame rendered in parts is put together in go at the change; they hold only
that frame.

**Copies a game's CPU reads.** A game that copies the frame out and then moves or reads
the bytes with the CPU needs the copy in RAM, in its texture format. `gx::set_copy_writeback`
takes a filter from the game; a copy it accepts is flagged, the renderer reads it back as it
makes it and encodes it (whole tiles, edges repeated; `copy_writeback` in `render_gl.cpp`),
and the guest thread puts the bytes at the destination at a later display copy
(`copy_writebacks_land` in `xf.cpp`). It encodes RGB565, RGB5A3 and RGBA8 from colour, and
the one-byte (I8, A8, R8, G8, B8; Z8, Z8M, Z8L) and two-byte (IA8, RG8, GB8; Z16, Z16L)
formats from colour or depth: the copy texture already holds each texel as the game reads it
back ("Copies read back in another format" above), so these are only packed, the one-byte
formats in 8x4 tiles and the two-byte ones, alpha byte first, in 4x4. A game that draws
object ids into the EFB and reads a small block of them back with the CPU, to find what is
under the crosshair, uses A8 for the ids and Z16 and Z8L for their depths. The filter's
`dest` is the physical address the copy register holds, not the game's pointer to it.

On the hardware the bytes are there by the game's next draw-done, and that is how it was
first done: at such a copy the front end sent the batch so far to the renderer and waited
for the bytes. But a frontend takes a batch as a frame. Each write-back cut the frame in
two, and every piece was drawn and shown as a frame of its own: a game copying three such
buffers a frame -- the ids, and two of depth -- went to a headset as four pieces, the scene
before the copies, two empty frames and the HUD after them, each held for a display frame,
so the game flickered between them at a quarter of its speed and the eyes never saw a
whole frame. (The flat window hid it: it presents only at the display copy.) Now a copy
does not end its batch. The renderer hands its bytes over (`copy_writeback_done`), and the
guest thread lands the copies of each frame at the display copy two after the one ending
that frame (`kWritebackLag`), where the renderer has had a frame's time to make them and in
practice is never waited on. The guest thread lands them at the same guest instruction in a
replay, so replays stay exact. The price is that the game reads its copy a few frames old,
which suits a buffer it reads every frame, like the ids under a crosshair, and would not
suit one it reads once, straight after making it. Before landing, the filter is asked again,
with `clear` false, whether the copy is still wanted: in the frames since, the game may have
freed that memory, and the bytes are dropped rather than written over its new owner.
`GCN_COPYLOG=1` prints each write-back as it lands or is dropped, with how many of its bytes
are not zero.

## Programs built in the background

Where the GL can build programs in parallel (`KHR_parallel_shader_compile`) and the
frontend asks for it (`render_set_async_shaders`; `GCN_ASYNC_SHADERS=0|1` overrides), a key
the cache does not hold is compiled and linked without waiting: `get_program` returns
nothing until `GL_COMPLETION_STATUS_KHR` says the program is done, and a draw that needs
it is left out of the frame (`g_draw_skip`). Something new on screen then appears a few
frames late instead of the frame stopping for the build. Replays and benchmarks never
asked: they keep every draw.

The headset frontends asked from 2026-10-19 to 2026-10-22, when builds were frequent: a
fresh install compiled every program at first use, and each held its frame about 90 ms
through ANGLE. Since games ship their keys (`SHADER_KEYS`, compiled before the first game)
and the cache keeps everything built since, a build mid-play is rare. What a skip left was
then the more visible fault: on the Vision Pro, a racing game's sea vanished for a frame or
two mid-race, and draws went missing in a first-person game too. A frame held a tenth of a
second reads as a hitch; a missing sea reads as the game broken. So no frontend asks now, and a missing program is built in the frame that
needs it, as it is on a desktop. `GCN_ASYNC_SHADERS=1` still turns it on.

The startup build (`render_shader_cache_step`), which compiles what the cache cannot
restore and the game's keys it lacks, starts programs sixteen at a time and only then
finishes them, so ANGLE's workers build a batch side by side. On the Vision Pro, a cold
start of a 968-key list (no cache, Metal's own shader cache emptied) took 23.3 s, where one
at a time had taken 58.5 s for 745: 24 ms a program against 78.

ANGLE already built programs on worker threads. What stalled was asking for the result:
the renderer read `GL_LINK_STATUS` straight after `glLinkProgram`, and any query of a
program waits for its build. ANGLE's default thread count is unlimited, so nothing has to
be set. A link failure is still fatal, found when the program completes.

The `[stall]` line (`render_report_frame`) counts the programs started in a frame of more
than 50 ms, the first draws of a program and blend state, and the draws left out.

## Fog's type

BP 0xF1 holds the fog's C in its low 20 bits, then the projection bit (20: set for an
orthographic fog) and the function, fsel, in bits 21-23 -- as `GXSetFog` packs its
`GXFogType`, `fsel = type & 7` and `proj = type >> 3`. The shader key reads the two back
into that type. Until 2026-10-16 it took bits 20-23 as the type, so the projection bit
landed as the function's lowest bit and the function was read one bit up: exponential fog
(4) came out as no fog at all, linear (2) as exponential and exp2 (5) as an orthographic
linear one. A game that fogs a room with linear fog was drawn too dense, and one whose fog
is exponential (water, say) was clear. The type is now a uniform (`u_fogmode`), not part
of the key. `GCN_DRAWLOG_VERBOSE` prints each fogged draw's
type, registers, colour and, for a perspective fog, the start and end distances they make.

## Constant destination alpha

`GXSetDstAlpha` (BP 0x42: the alpha in bits 0-7, enabled by bit 8) makes every draw with
alpha updates on store that constant in the EFB's alpha instead of the TEV's; the TEV's
alpha still decides the alpha test and the blend. The renderer ignored the register, and
every draw stored its own alpha. A game that marks pixels for a later full-screen pass
through the EFB's alpha then marks the wrong ones. One game sets 0xE7 on nearly every
draw and turns it off only for its shadows, whose alpha a copy of the EFB (A8, half size)
then turns into a darkening quad (`4 * (alpha - 0xE7)`). Storing the TEV's alpha left
surfaces whose alpha came out 0xFF -- a large floor panel in front of the camera -- marked
in the shadows' place, so the quad darkened them instead of the shadows, and the copy's box
filter left a pixel-wide band of them undarkened round anything in front -- a bright halo
round the characters -- while nothing cast a shadow.

`dst_alpha_mode` (`shadergen.cpp`) decides it per draw: the shader writes the constant as
its alpha (`u_dstalpha`); when the blend reads source alpha, the TEV's goes out as a second
output and the colour's factors become `GL_SRC1_ALPHA` / `GL_ONE_MINUS_SRC1_ALPHA`, and the
alpha channel's are `GL_ONE, GL_ZERO`. Dual-source blending is core in desktop GL 3.3 and
`GL_EXT_blend_func_extended` on ES; without it, a blended draw that reads source alpha
still stores its own. The verbose draw log prints the register as `dstalpha=`.

## Depth past the viewport's range

GX clips depth before the viewport, at `-w <= z <= 0` in clip space, and clamps the depth
the viewport then makes of what is left to the buffer's 24 bits. A viewport may map depth
well past that range: a far of 10 instead of 1 squeezes the scene into the front tenth of
the buffer and leaves everything farther at the maximum. GL clips after the viewport, at
its own `[-1, 1]`, so it threw away everything past that tenth -- a whole menu backdrop
drawn that way was missing. On desktop GL the renderer now enables `GL_DEPTH_CLAMP`, which
turns off GL's near and far clipping and clamps depth instead, and the vertex shader clips
where GX does through `gl_ClipDistance[4]` and `[5]` (`z + w` and `-z` before the viewport).
Every program writes those two -- the copy and background shaders write 1 -- since an
enabled clip distance a shader leaves unwritten is undefined. The eye paths write GL's own
planes there, which keeps their clipping as it was. GL ES has no depth clamp in core and
keeps GL's clipping. `GXSetClipMode(GX_CLIP_DISABLE)` (XF 0x1005) is recorded in the pixel
state and shown in the draw log as `noclip`, but not yet honoured.

GX's near test is not exact IEEE either. Measured on a Wii (Dolphin issue 6914), a clip z +
w of -2^-23 (-1.19e-7, one float step past -1 at w 1) draws and -2^-22 is clipped; Dolphin's
hardware test for it (`hwtests`, `gxtest/clipping.cpp`) puts it as the GPU not implementing
IEEE floats strictly, so that the sum "in fact is treated as zero". Why is not known (Dolphin
PR 1366: "unclear why exactly it works on real hardware"). The renderer does what Dolphin
does: z is scaled by 1 - 1e-7 (in float, 1 - 2^-23) before the test, which at w 1 lets the
first through and clips the second, and leaves the far plane at z 0 exact. On GL ES, where
GL's own planes stand where a full-range viewport puts GX's, the scaled z also makes the
depth, which moves it by at most a step or two of the buffer.

Games draw a full-screen 2D layer just there: an orthographic projection with its near
plane at 0 and the layer at view z 1e-4, which in float comes to a clip z + w of exactly
-2^-23. Clipped exactly, a full-motion video was thrown away whole and the screen stayed
black (the decoded frames, in the textures, were fine). This note used to say both planes
got 1e-5 of w, a guess about 80 times wider than the measurement allows, and applied at the
far plane, where nothing was measured.

## Z freeze

With gen mode bit 19 set (`GXSetCoPlanar`) a triangle's depth is not its own: GX evaluates
the plane of the last triangle it set up without z freeze, at each pixel. A game sets that
plane with a triangle it culls: one placed at the far end of the frustum, then a sky box
drawn with z freeze, keeps the sky behind planets, distant craft and far terrain whatever
the sky's own geometry. Ignored, the sky wrote its own depth, a hundred units out, and
everything farther failed the depth test behind it. The flat pass now takes the plane of
each triangle draw's last triangle as it goes (`zfreeze_plane` in `render_gl.cpp`: the
vertex shader's own placement, in the target's window coordinates, culled draws included)
and a z freeze program writes `gl_FragDepth` from it (`u_zplane`). Before any plane in a
frame, a z freeze draw keeps its own depth.

An eye takes the plane the same way, from the triangle as the eye sees it
(`zfreeze_plane_eye`): the eye's projection and view, the depth mapped into the draw's band
as the vertex shader maps it, in the eye target's window coordinates. A triangle placed by
the camera (positions in view space, as a sky's reference triangle is) goes through the
eye's view of the camera, as apply_state draws it. Keeping the sky's own depth in an eye
hid everything past the dome: in a flight over a surface only the craft and the HUD were
left.

## Frames rendered in parts

A game whose EFB cannot hold its frame (anti-aliased, the EFB is 640x264) renders it in
parts and copies each to its place in the XFB, with strips to a scratch buffer between
them; the renderer assembles the parts (`Xfb` in `render_gl.cpp`). A batch used to end at
every display copy, so such a frame arrived as five batches, and that broke both headset
paths: the OpenXR frontend takes one batch per display frame, which would have run the game
at a fraction of its speed, and an eye drew every batch as a frame of its own, the last of
them a strip with nothing in it. Now the front end tracks the XFB rows each display copy
writes as the renderer does (`display_copy_ends_frame` in `xf.cpp`) and ends a batch only at
the copy that completes a frame, or one that is a whole frame by itself. Strips to an
address that never fills ride along in the next batch. A game whose display copies are
whole frames sees no change; the flat frames of a game in parts are byte-identical.

Each part draws the same scene through its own window of the frame. An eye has no window,
so it draws the commands up to the first part's display copy and leaves the rest to the
flat pass (`first_part_end`); strips copied before the first part, left over from the
previous frame, have no draws in front of them and do not count. `display_size` takes such
a frame's height from the VI rather than from a part.

## Normals a vertex does not carry, and emboss

A vertex format without a normal, or with a normal but no binormal and tangent, takes the
last ones loaded: the transform unit keeps them, as Dolphin has it. They were left
uninitialised. An emboss texgen also takes the binormal and tangent through the normal
matrix without normalising them -- a game scales them so that the light's direction along
them is the bump's offset in texels -- where the front end normalised them. Between the two,
a bump-mapped hull's second, shifted sample of its own texture landed a sizeable fraction
of the texture away, and its panel lines crawled over it as bright streaks.

## Texture offsets for lines and points

`GXEnableTexOffsets` with the offset `GXSetLineWidth` or `GXSetPointSize` gives (SU_LPSIZE
bits 16-18 and 19-21, per coordinate in SU_SSIZE bits 18 and 19) makes the rasteriser run a
coordinate's s from its value to value + 1/n across a line's width, and s and t across a
point. A game draws antialiased lines this way, from a texture whose alpha is a profile
across u, clear at both edges. GL draws a line one pixel wide with nothing across it, so the
front end moves each such coordinate to the middle of its range when it packs the vertices
(`line_point_tex_offset` in `xf.cpp`). Left at the edge, every line was fully transparent.
Lines are still one GL pixel wide at any width the game asks for.

A point is a sprite, though: GL draws it at the game's size, and a particle textured with a
puff of smoke or a spark needs the whole texture across it. With every fragment sampling the
middle of the range, smoke, dust and sparks came out as flat squares of one texel's colour.
So for a draw of points the fragment shader spreads each such coordinate back out with
`gl_PointCoord` (`u_points`, `u_point_off`, set per draw in `apply_state`; 0 for anything
else, where `gl_PointCoord` is undefined): from the vertex's value at the point's top left to
value + 1/n at its bottom right, as GX does. Points keep their size in EFB pixels in an eye.

## Draws pulled towards the camera

A game can draw a shadow or a decal over the ground pulled along the lines of sight towards
its camera, so that it wins the depth test against the surface without changing the
picture. In an eye it floats that far in front of the surface. A game's eye filter answers
`EyePushOut` for such a draw, and `render_set_push_out(units)` says how far it was pulled:
each such state is scaled about the camera so that the centre of its vertices in the frame
is that much further away (the same machinery as `render_set_hud_push`). 0, the default,
leaves it where it was drawn.

The eye draw log (`[eyedraw]`) prints each state's factor as `push=`. Its layer name is
only rewritten when the program's projection uniforms change, so it can carry over from an
earlier draw with another program; `push=` is the factor actually used.

## The eye's far plane

An eye's projection comes from the frontend, with `VrConfig::far_m` (2 km by default) as its
far plane. A world whose scenery stands farther out than that lost it in stereo: the eye
clipped what the flat view drew, and as the plane turned with the head the gap moved across
the scenery. A perspective draw in an eye now takes its far plane from the draw's own
projection (`eye_proj_for`): GX's z' = p4 z + p5 against w = -z is 0 at a distance of
p5 / p4. The eye's near plane stays. The z freeze plane in an eye uses the same projection.

## Depth bands in an eye

A viewport's far depth is clamped to the buffer's 24 bits before anything is made of it
(`vp_far`), as GX clamps the depth it writes. A game can pin its sky to the back of the
buffer with a viewport of no depth at 2^24 itself (scale 0, offset 16777216); GX writes
0xFFFFFF there, which passes LEQUAL against a cleared buffer. Until 2026-10-20 the renderer
took the offset as it was, put the sky a hair past the far plane, and GL clipped all of it:
the clear colour stood behind the world, black on the screen and in the eyes, and in a
scanner's view, which colours by ids in the frame's alpha, the eyes' leftover alpha there
coloured the sky a different id every frame.

GX has no depth-range call, but a viewport carries a z range, and a game can confine a draw
to a band of the depth buffer with it, layer by layer. The flat path has always applied the
viewport's z terms; an eye now maps its own depth into the draw's band too, which keeps the
game's layering and the eye's depth within each layer. A full-range viewport maps to itself.
The morph between theater and stereo (`u_vr` 3) maps depth the same way. Until 2026-10-14 it
did not, so for the whole transition a sky modelled tens of units out kept its modelled depth
and hid the world behind it, and pillars and ships came back only as the morph finished.

Two layers can also be placed differently in stereo, keyed on their band, for a game that
names them (`render_set_depth_layers`; `background_band`, `foreground_band` and
`foreground_scale` in `vr.txt`, usually set by the game's `config_defaults` hook). Both are
off by default.

- **Background** (a band starting at or past `background_band`) is drawn at infinity: turned
  with the head, not moved with it, and the same in both eyes. A sky modelled a short way out
  around the camera otherwise has the disparity of something near. `GCN_EYE_SKY=0` turns this
  off.
- **Foreground** (a band ending at or before `foreground_band`) is scaled towards the camera
  by `foreground_scale`. A game models a weapon or a visor large and far off, because a flat
  picture shows only angular size; scaling about the camera keeps that angular size in each
  eye and brings it nearer, so it reads smaller.
- **HUD** (a band ending at or before `hud_band`, inside the foreground's) is scaled by
  `hud_band_scale` instead, for a game whose HUD is geometry in a band of its own: modelled
  twenty units out, at the weapon's scale it stood ten metres off, a billboard; at a tenth
  it is at arm's length, the same angular size, with the weapon where it was. One scale
  does not suit a piece modelled far nearer than the rest: a flat element a few units out,
  where the rest is some tens, came to a few tens of centimetres from the eyes, painful to
  look at. `hud_push_below` and `hud_push_to` (`render_set_hud_push`, off by default) take a
  state whose nearest vertex in the frame is nearer than the first and scale it about the
  camera, on top of the layer's scale, until that vertex is at the second: the same angular
  size, at the depth of the HUD around it. The draw log names its layer `hud-band(pushed)`.

A perspective draw the game placed in view space itself -- a position matrix with no tilt,
in the camera's own frame (`PixelState::view_space`) -- is by default something held in
front of the camera: it takes the head's transform but not the world's pitch correction or
the game's own eye, so a rig of lights the game hangs before its camera stays there. A game
whose view-space draws are billboards instead -- sprites turned to face the camera but
standing at points in the scene, which is how one marks its item boxes -- says so with
`view_space_world` in `vr.txt` (`render_set_view_space_world`, usually from its
`config_defaults`), and they are drawn as world geometry: their vertices are in the camera's
frame as every world vertex is. Held before the camera, they stayed where the chase camera
saw them while the game's eye moved off into the driver's seat, and hung in the sky above
their boxes.

A game can also leave draws out of the eyes altogether (`vr::GameHooks::eye_filter`, a
`gx::EyeFilter`): the renderer asks it once per pixel state per frame, with what it knows
of the draw -- orthographic or not, indirect texturing, whether it samples an EFB copy and
whether of the whole frame, the depth band, and each texture's content hash
(`TexData::hash`, the same in every run, printed by `GCN_DRAWLOG` and `GCN_TEXLOG`) -- and
it answers keep, hide that state's draws, or hide the whole object: every draw of the
frame sharing a position matrix with one of them, which is how the untextured parts of a
rigid model go with the materials that name it. The flat view is untouched. What a game uses it for: the materials of a helmet model drawn in
the HUD's band, which on a television is the picture's edge and in a headset is a frame in
mid-air; and a screen-space ripple -- a copy of part of the frame drawn back over itself
orthographically through an indirect texture -- which the eyes would paint on the HUD frame
as a distorted square in the air, since an ortho draw has no depth to give it.

A foreground layer also keeps the game's own depth inside its band (`u_vr` 4 in the vertex
shader): the depth the flat view writes, from the camera's position and the game's
projection, instead of the eye's. A HUD's band can be 1/512 of the buffer, and the eye's
depth -- its near plane a few centimetres out -- squeezed into that cannot tell apart
surfaces closer than a large fraction of a unit at the distance a game models a HUD at: a
3D map 16 units out, its faces and outlines a few hundredths of a unit apart, broke into
stripes in two frames of every six. The game's projection was made for that band. The
order between layers is the bands' either way, and within one layer the camera's depth and
an eye's differ only by the eye's offset. `GCN_EYE_FGDEPTH=0` writes the eye's depth again.

That depth is worked out per fragment, not per vertex (`ShaderKey::fg_depth`). The game's
z/w is linear in the camera's screen, not in an eye's: interpolated between the vertices in
an eye turned away from the camera, it is wrong across a face, the more so the wider the
face and the nearer the camera. A weapon held in the hand and looked at from the side, a few
tens of centimetres out, has large faces at exactly that angle, and the error let the parts
inside it win the depth test against its shell, which opened. The vertex shader passes the
game's clip z and w, both linear in the vertex, so their perspective-correct interpolation
is exact, and the fragment shader writes their ratio into the band. Only the programs of
draws an eye gives such a layer write `gl_FragDepth`, so every other draw keeps early depth
testing. `GCN_EYE_FGFRAGDEPTH=0` interpolates the vertices' depth again, for comparing.

`GCN_DRAWLOG=<frame>` prints each draw's band and view-space box, which is how a game's
layers are found. In stereo the flat pass is trimmed (see above) and logs only what it
draws; `GCN_EYE_FULLFLAT=1` makes it list the whole frame.


## The FIFO's watermarks

A game that holds the GP at a breakpoint for a frame while it writes the next keeps
writing until the CP's overflow interrupt suspends the writing thread (the SDK's
`GXCPInterruptHandler` and `__GXOverflowSuspend`), and its underflow interrupt, once the GP
has drained below the low watermark, resumes it. `cp_watermarks` in `gx/fifo.cpp` sets the
status bits whenever the write distance crosses the marks and raises the CP interrupt
through the enable bits the SDK toggles. Without it the writer lapped the 64 KB FIFO: the
lines the GP had not reached were overwritten before it got there, and what it then
parsed was a later frame's vertices.

A FIFO's end register names its last line, not the address past it: the SDK sets it to
`base + size - 4`, and the hardware wraps after the line at the end is written (the CPU's
write pointer) or read (the GP's), as Dolphin has it. Wrapping a line early lost the last
line of a buffer filled to the brim -- which a display list sized by a dry run is: the write
pointer came back to the base with its wrap bit set, `GXEndDisplayList` took that for an
overflow and returned a size of zero, and every call of the list drew nothing.
`cp_end_excl` in `gx/fifo.cpp` is the exclusive end the arithmetic uses.

## Texture coordinate scale

A texture coordinate's scale comes from its slot's `SU_SSIZE`/`SU_TSIZE` registers (BP
0x30 + 2n and 0x31 + 2n, size minus one in the low 16 bits), not from the texture the stage
samples. The SDK sets them to the image's size, so for most draws the two agree. A draw that
submits pixel coordinates, such as a font atlas, sets them to 0: a one-texel scale. Scaling
those by the image instead sends them far outside it, and the glyphs disappear.
`u_texcoordscale[8]` carries the per-slot scale (`texcoord.h`). Regular and indirect stages
use it; a stage whose coordinate an eye has moved into an EFB copy's screen space still
scales by the copy.
`GCN_TEXCOORD_SCALE=texture` brings back the old scaling, by each stage's bound texture, for
comparing a scene both ways.

## Internal resolution

The EFB is drawn at a multiple of its 640x528, the internal scale (`--scale=N`,
`render_set_internal_scale`, the `graphics.internal_scale` setting). The scale may be a
fraction such as `2.25`. It's kept to a step of 1/16, at which the EFB's width and height are
whole numbers of pixels, between 1 and `kMaxInternalScale`. Every scaled edge (scissor rects,
copy rects, XFB strips, the EFB itself) goes through one rounding (`sc` in `render_gl.cpp`),
and a rect's size is the difference of its scaled edges. So rects that meet in the EFB still
meet when scaled, and at a whole-number scale everything is exactly as before. A copy written
back to RAM reads each hardware pixel from the middle of its block of samples.

Match output (`--scale=window`, `render_set_match_output`, the `graphics.match_window`
setting) picks the scale before each flat frame. It's the smallest step at which the picture
covers the rect it's shown in, pixel for pixel. That rect is the window letterboxed to 4:3, or
to the widescreen aspect when `--aspect` is set. The picture's size is the guest rect last
presented. So a 640x480 picture in a 2560x1440 window is drawn at 3x (1920x1440), and in a
3840x2160 one at 4.5x. Widescreen shows the EFB's 640 columns wider than 4:3, so the width
decides there: 16:9 at 2560x1440 is drawn at 4x, with a third more rows than the window has. A
new window size takes effect once it has held for 8 frames, so a drag doesn't rebuild the EFB
at every step. Turning match on takes the size at once. The VR paths never use it.
`--window=WxH` opens the window at that size, for trying a size without the screen.

The approach follows xSNAIRZx's fractional scale and "Match window" in their fork of this
runtime (MIT). Theirs rounds the matched scale to half steps; this one to 1/16.

## Upscaling

`render_set_upscaler` picks how the present brings a picture up to the rect it is shown in,
when the picture is drawn smaller than that rect. 0, the default, is the bilinear blit the
renderer always used. 1 is AMD FidelityFX Super Resolution 1 (FSR 1), in two passes:

1. EASU scales the picture's rect of the EFB (or the XFB image) to the output rect's size, into
   an RGBA8 texture of that size. Each output pixel takes the 12 nearest input texels. Their
   luma gives a local edge direction and strength, and a Lanczos-2 kernel, turned to that
   direction and stretched along the edge, weighs them. The result is clamped to the four
   nearest texels' range, so edges do not ring.
2. RCAS sharpens that texture into the output rect: each pixel is pushed away from its four
   neighbours, as far as keeps every channel inside 0..1, less where it looks like noise.
   `render_set_sharpness` sets it in stops: 0 is the most, each stop halves it, and 0.2 (the
   default) is AMD's recommendation.

The shaders are `runtime/gx/fsr1_glsl.h`, our own GLSL for 3.30 and ES 3.00 (texel fetches,
full precision). The method is AMD's, under the MIT license (`THIRD_PARTY.md`).

FSR runs only when the picture is smaller than the output rect in at least one axis and not
larger in either. At or above the output's size the blit shows it as before, with no RCAS
pass: sharpening a picture that is not upscaled changes how the game looks, and that is a
different setting. Its programs and texture are made at its first use, so with it off the
present is exactly as it was. Both passes run in the present itself, in the frame they
show, so FSR adds no frame of latency.

To draw below the output's size, lower the internal scale, or use match output with a
fraction (`render_set_match_fraction`): match output then picks the step that covers that
fraction of the output rect. AMD's FSR 1 quality modes are the output divided by 1.3, 1.5,
1.7 and 2 in each axis.

`GCN_UPSCALE_TIMING=1` prints the GPU time of the present's blit, or of the two FSR passes,
averaged over 300 presents (desktop GL only). `GCN_DUMP_OUTPUT=1` makes frame dumps of the
output rect after the present, at the output's size, so the upscalers can be compared
(diagnostics.md, "Frame dumps").

## Widescreen

`--aspect=16:9` (or `GCN_ASPECT`, or `render_set_aspect`) shows frames wider than 4:3 without
changing the EFB. The approach follows xSNAIRZx's widescreen in their fork of this runtime (MIT).
Each draw is mapped `x' = s*x + b` in the EFB's normalized x, after its viewport, where `s` is
4:3 over the new aspect (0.75 for 16:9). The frame is then stretched by `1/s` when it is
presented. So:

- the 3D scene (a perspective draw whose viewport spans at least 90% of the frame's width)
  is narrowed in the EFB, which stretched back out is the same picture with more of the world
  at the sides;
- the 2D draws over it are narrowed the same way and keep their proportions. A marker the
  game placed over a point of the scene with its own 4:3 projection still lands on it, since
  the scene moved by the same map;
- a 2D draw that spans the frame (`render_set_wide_full`, 0.95 by default: a backdrop, a fade,
  a copy of the frame put back) is left as drawn, so it fills the wider picture;
- a 2D draw, or a 3D one through a smaller viewport, can be kept at its distance from the
  frame's nearer side instead of the centre (`render_set_wide_anchor`): a box lying wholly
  beyond `split` on one side moves out with that side. 1, the default, keeps everything
  centred. The rule is by position only, so a game turns it on with a split that suits its HUD;
  a marker following something into that part of the frame moves out with the HUD. A draw
  lying wholly on a panel drawn before it in the frame stays centred with it, so the text,
  cursor and icons of a menu box that crosses the split stay in their box, though they lie
  beyond the split themselves. A panel is a centred 2D draw of triangles lying wholly in its
  viewport, and not across the frame: lines, or sprites reaching past the frame's edges, are
  not drawn on;
- a game can list textures (`render_set_wide_centred_textures`, by content hash, as the draw
  log's `t0=` shows) whose draws are never anchored, whatever their position: they stay
  centred, with the scene. It is for a marker the game places over a point of the scene (an
  aiming reticle, a lock-on bracket, a label over a target). Such a marker crosses the split
  as the point does, and by position alone it would jump outward there, its pieces tearing
  apart where each crosses it;
- split screen (`render_set_wide_split_views`, off by default): a perspective viewport that runs
  from one side of the frame to its middle, at least 40% of the frame across and down, is taken
  for a player's view, and so is one centred across the middle in a frame that has side views
  (the third of three players). Each view keeps its place in the EFB and shows a wider scene in
  it: its draws are mapped about the view's own centre, and its scissor stays as drawn, so the
  view, stretched out, is 1/s times as wide at its own proportions, a side view running from the
  wide frame's side to the middle. A 2D draw lying wholly in a view moves with the view's nearer
  edge: one in its left half with its left edge, one in its right half with its right edge, and
  one across its middle, or with a listed texture, with its scene. So in a side view the HUD in
  the outer half keeps its distance from the frame's side, and the HUD in the inner half stays.
  A scissor around the whole view stays as drawn too. A 2D draw that fills 95% of the view both
  ways (its background colour, a fade) is left as drawn, as one that spans the frame is, so it
  fills the wider view. It is still a panel for the draws on it. A flat band from side to side
  of the view is left as drawn too, however low it is. A frame with split views is shown wide; without the setting,
  a frame whose scene is drawn only through them is shown 4:3;
- a scissor rect moves with its draw, unless it spans the EFB's width. A scene shown in a
  window, its scissor on the window's inner edges and the window's frame drawn across the
  picture (and so stretched with it), would then be cut at the 4:3 window's place inside the
  wide one. `render_set_wide_scene_scissor(span)` keeps a scene draw's scissor as drawn when
  it spans at least `span` of the frame, so the wider scene fills the window. It is off by
  default; `GCN_WIDE_SCENE_SCISSOR` overrides it;
- the off-screen passes (`mark_offscreen_passes`) are left alone, since what they draw is a
  texture. So is a texture made in a corner of the EFB after the frame's first draws, with
  no copy between: the draws just before a clearing copy of part of the frame (not the
  display copy, not one the frame's size), all lying inside the rect it copies. The pass
  test misses these, since their pass starts with the frame's first draws, which lie outside
  the rect. Mapped like 2D draws, their picture was narrowed inside the copied rect and the
  rest of the rect stayed empty, a dark strip down one side of the texture;
- a batch with no 3D scene across it (a menu, a movie, a still) is shown 4:3 as it was made, so
  a game switches between 16:9 and 4:3 frames as it goes between the two;
- a change between the two on lit frames makes the picture jump in width while it is on
  screen. `render_set_aspect_fade(seconds)` (off by default; `GCN_ASPECT_FADE` overrides it)
  hides it: each present also draws the picture into a 32x32 probe, and at a change the
  probes of the frame before and of the new frame are read back. When both have a sample
  brighter than 16 of 255, the new frame is shown black and the picture fades in over that
  many seconds of guest time. A change next to a black frame shows as it is. The read back
  waits for the GPU, but only at a change. Only the output is darkened: the guest, its
  timing and the frame dumps are as before, though a `GCN_DUMP_OUTPUT` or `GCN_DUMP_WINDOW`
  dump shows the fade. With the fade on, stderr logs each change as `[aspect] frame <n>: to
  wide|4:3, from a lit|black frame to a lit|black one`, with `: fade` when it fades.

`wide_plan` makes these decisions for each batch before it is drawn, from the draws' viewports,
scissors and the boxes their vertices cover. The VR paths never use any of it. A dumped frame
(`--dump-dir`) is stretched to the aspect it was shown at.

What it cannot do is draw what the game culled. A game that culls to its own 4:3 view leaves
things missing at the new sides, and that has to be widened in the game. `GCN_WIDE_LOG=N`
reports, every Nth frame, the scene draws lying wholly beyond the 4:3 frame's sides and how far
out the farthest of them starts. If nothing lies past the old sides, the game culls to them.
If things lie past the wide frame's sides too, it culls with room to spare.

Other limits: the scene is drawn into the same 640 pixels across, so at `--scale=1` its pixels
are stretched by `1/s`. A higher `--scale` covers that. A grab (a copy of part of the frame, put back
where the game's 4:3 projection says) and a screen-space reflection lookup at the new sides
read what the game expected to be at those places, not what the wider scene put there.

### HUD scale

`render_set_hud_scale(k)` draws the 2D draws of a frame that has a scene `k` times as large, at
any aspect, and `1` (the default) draws everything as the game did. It reuses the sort of
`wide_plan`: the draws it leaves as drawn (backdrops, fades, off-screen passes) stay so, and
each other 2D draw gets an anchor from the side the anchor rule puts it on. Across the frame,
or the split view it lies in:

- in x: the left edge for a draw wholly in the outer part of the left side, the right edge for
  the right side, else the middle (a draw lying on a centred panel takes the panel's);
- in y: the top edge for a draw whose middle is in the top half of the region, the bottom edge for the
  bottom half, else the middle.

The draw is mapped `x' = ax + k (x - ax)` (and y) in the EFB's normalized coordinates after its
viewport and before the widescreen map, so a bar in a corner grows from the corner, towards the
middle. A draw's scissor is scaled the same way unless it spans the whole EFB. A 2D shape reaching
more than 8 pixels past the frame is taken for something that follows points of the scene, and is
left as drawn. A draw sampling a texture of `render_set_hud_pivot_textures` scales about its own
centre instead, to stay on its point (a marker over the scene).

Which frames count is the game's to say: the scale only applies to a frame with a scene, so the
game sets 1 for the moments it does not want it (a menu with a 3D window, a pause screen) and the
value otherwise. It takes effect from the next frame drawn. `GCN_HUD_SCALE=<k>` forces it, and
`GCN_DRAWLOG` prints `hud=<k>@<ax>,<ay>` (the anchor, normalized) for each scaled draw. At 1 the
frame is drawn exactly as before.

## Solo view

`render_set_solo_view(x, y)` shows one view of a split screen on the whole frame. A game
uses it when the other views are of no use to anyone, such as views that only computer
players use. The point (EFB pixels from the frame's corner) picks the view; a negative x
turns it off, the default. The game decides when; the renderer only finds the views.

`solo_plan` makes the decisions for each batch, before `wide_plan`:

- **Views:** the distinct perspective viewports at least 30% of the frame across and down,
  and smaller than the frame in one of the two. With fewer than two, or with a copy written
  back to RAM, the frame is drawn as it is.
- **The map:** the view's box goes to the frame's box, with scale `mx` across and `my`
  down. A scene draw through the view gets the viewport and the scissor of the map. A scissor
  edge within a pixel of the view's edge goes to the frame's edge: a viewport can lie half a
  pixel off the scissor around it, and scaling that half left a strip undrawn. Where
  the view's shape is not the frame's, `k = min(mx, my)`, and the projection is narrowed
  on the long axis by `k/m`. So the scene keeps its proportions and shows more beyond the
  view's sides. This is the widescreen trick, and a marker the game placed with the view's
  own projection stays on the scene when it is centred.
- **2D draws:** decided by the box they cover (viewport, scissor and vertices).
  - Across 90% of the frame or more (a clear, a fade): left as drawn.
  - Filling 95% of the view (a backdrop): mapped as the view is.
  - Inside the view: scaled by `k`, and kept at their distance from the nearer side of the
    view. A draw across the view's middle, or with a texture listed by
    `render_set_wide_centred_textures`, stays centred. So does one lying wholly in the band of
    heights that the game names with `render_set_solo_scene_band` (none by default): a sight
    made of small pieces stays in one piece there, whatever its textures.
  - A draw through another viewport that lies in the view (a sprite in the frame's own
    pixels) is treated in the same way.
  - A band from side to side of the view goes from side to side of the frame.
  - A banner (a flat quad at least 45% of the view across and four times as wide as tall)
    stays centred, and so do the draws made right after it that touch it: a portrait, a light
    at its end. By position alone they would go to the side they lie on.
- **Left out:** the other views' draws, and the draws lying in the other views.
- **Widescreen:** `wide_plan` runs after this, on the shown draws only. A draw right of the
  middle must not count as lying in the hidden view, which would move it. A view with the
  frame's shape keeps all its 2D draws centred, as they are in the split, and only bands and
  sheets across it fill the wide frame. With the HUD scale on, they go by side as in any frame:
  each side scales about its own edge, and the pieces on a panel stay with the panel. In
  a view of another shape, the draws that this plan centred stay centred.
- **Left alone:** the off-screen passes and the corners the EFB copies take, as in
  widescreen.

The guest must not see any of it. A frame with a depth read (PeekZ) is drawn twice: first
as the game drew it, for the reads, then the one view for the screen. The new states are
copies added to the batch, so the game's own states are not changed. The frame then has a
scene across it, so `wide_plan` widens it as a one-view frame. The VR paths never use it.
`GCN_SOLO_LOG=1` logs each change: the views, the scale and the draws mapped and left out.

## Texture swaps

A game can have some of its textures drawn from pictures of its own, for example a sign that
names a button, redrawn for the player's controller (`render_set_texture_swap`). It gives:

- the content hashes of the textures it may swap (the draw log's `t0=`);
- `pick`, called for each draw of one of them before the frame is drawn, with the texture's
  hash and size and the box the draw covers in the frame. It answers 0 for the game's own
  texture, or a number that stands for a picture;
- `make`, called once for each picture, with the texture's decoded top level. It returns the
  picture at `scale` times the texture's size: the internal scale, rounded up, at most 4.

The renderer keeps the decoded texels of the listed textures (nothing for any other), and up
to 8 pictures for each. They go with the texture. A picture has one level, and it is sampled
with the wrap and filter modes the game set. A draw's coordinates are scaled by the size in
the texture registers, not the size GL has, so a larger picture lands exactly where the
texture did.

Only what the GPU samples changes. The guest's memory, the texture cache and its hashes are as
they were, so a replay is the same with any answer from `pick`, and with 0 the draw is the one
the renderer always made. Only the flat pass swaps. The eye passes draw the game's textures.

## Texture packs

A player can have the game's textures drawn from the files of a texture pack in Dolphin's
format (Graphics > Textures > Texture pack, `graphics.texture_pack`). Original, the default,
is the renderer without any of this. `runtime/gx/texture_pack.h` says what each part offers.

**Packs.** Each folder in `textures/` is a pack, with any folders inside it. `textures/` is
looked for beside the executable, then in the working directory, once, at the start: the menu's
choices are fixed from then on. When a pack is picked, a thread reads its file names.

**Names.** `tex1_<w>x<h>[_m]_<texels>[_<palette>]_<format>[_mip<N>][_arb]`, `.png` or `.dds`:

- the size is the game's texture's, not the file's. The file can have any size up to 8192;
- `_m` says the game's texture has mipmaps. The loader ignores it, since an emulator that
  counts levels a little differently would otherwise miss;
- `<texels>` is xxHash64, seed 0, of the top level as the game holds it, in 16 hex digits;
- `<palette>`, for the indexed formats, is the same of the palette from the lowest entry the top
  level uses to the highest. A `$` in the place of either hash stands for any. An exact name
  wins, then `$` for the palette, then `$` for the texels;
- `<format>` is the GX format's number (0 I4, 1 I8, 2 IA4, 3 IA8, 4 RGB565, 5 RGB5A3, 6 RGBA8,
  8 CI4, 9 CI8, 10 CI14, 14 CMPR);
- `_mip<N>` is a smaller level in a file of its own, and `_arb` says that the levels are
  pictures of their own, so none are made for it.

The texture cache keys a palette by the entries the texels use, one by one. It keeps that hash for
as long as the palette memory holds the same (`g_tlut_line`, a hash of each 512-byte line, made
when a palette is loaded), since a scene of many small draws looks a texture up thousands of times
a frame. `tests/texture_cache_test.cpp` tests that a changed palette changes the picture. The name's hash
also covers unused entries between them. If a game changes only those, the cached texture keeps
its first name; a `$` is the way round that.

**Files.** PNG through stb_image, and DDS with BC1, BC2, BC3, BC7 or 24-bit or 32-bit color, and its
mipmaps. The GPU takes the compressed forms as they are, so they need no decoding, and less
memory: a DDS is used if both are there. A PNG with no smaller levels gets them from the GPU. A
DDS has smaller levels only if its header has the flag for them, whatever its count says, and a
count of 0 with the flag is a full set. An emulator reads the header the same way.

**Loading.** The first draw of a texture that has a file asks for it, and one to three threads
read and decode. The renderer uploads what is ready in slices of about 1 MB, for 2 ms a frame,
between frames (`pack_frame`). Until all of a picture is there, the draws take the game's
texture, so no frame waits for a pack. The threads stay at most 256 MB ahead of the renderer.

**Memory.** Textures are kept by file, so one the game drops and decodes again is not read
again. `graphics.texture_memory` (1024 MB) limits what they take on the GPU. At the limit,
the ones not drawn for longest go, but none drawn in the last 60 frames. If there is still no
room, the game's texture stays, with one line in the log, and it is tried again after 600 frames.

**Sampling.** The game's wrap modes, filters and LOD bias apply. A picture k times as large has
log2(k) levels above the game's top one, so the game's LOD limits move by that many. Where the
game has no mipmaps but filters, the picture's levels are used down to the game's own size, so a
large picture drawn small does not shimmer.

**Mods** (mods.md) can have textures too. They are in the same index and win over the pack's, so all of
this applies to them. With such a mod on, the loader works with Original picked too.

**What cannot be replaced:** copies of the screen, which have no texels in memory, and the
palettes they are read through. A swapped picture (above) wins over a pack's.

**Failures.** A file that is missing, damaged, too large or in a format that the driver lacks
gets one line in the log, and the game's texture stays. The performance overlay counts them.
The renderer asks the driver after each slice whether it took it (`pack_check`), since a texture
with a refused slice is black. A compressed file then starts again with each level in one call.
If the driver refuses that too, the game's texture stays.

**Drivers that draw a texture black without an error.** One was found: AMD's for Windows
(25.10, an integrated GPU). It took storage from `glTexImage2D` with a compressed format and no
picture, then slices with `glCompressedTexSubImage2D`. There was no GL error, and
`glGetCompressedTexImage` gave the right bytes back. But draws got black, on every level, for many
pictures with a level whose side is neither a multiple of 4 nor a power of two: 300x180 from two
levels on, 640x480 and 96x96 from five, 640x448 from six, 1022x510 from nine. Other pictures were
right. It was the same for BC1, BC2, BC3 and BC7.
Storage from `glTexStorage2D` is right there, and it is what the renderer uses. GL has it from 4.2
or with `ARB_texture_storage`. Only without it does `glTexImage2D` make the storage.

Because no question to the driver finds such a fault, each file is also drawn once before the game's
draws use it (`pack_look`): 16 texels of each level, the files of one frame together, read back a
few frames later without a wait. The loader's thread has decoded the same texels (`probe_levels`; its
decoder gives the same BC7 values as two GPUs, and BC1 to BC3 within 7 of 255). If two or more
texels of a level are far off, a compressed file goes up again a level at a time, and if that
helps, the later files go that way from the start. If it does not help, the game's texture stays.
`GCN_TEXPACK_STORAGE=0` and `GCN_TEXPACK_FAIL` test all of this (`diagnostics.md`).

**Smaller levels that are not the picture's.** Some packs have smaller levels with nothing in
them, or black ones. An emulator that uses a file's smaller levels only where the game has mipmaps
may never show them, but here a picture that is drawn small would be black. The loader's thread
compares each level with the one before it (`drop_bad_levels`): the mean colors and alpha of 8 x 8
parts. It drops a level that has only zero bytes, one that has less than a quarter of the light or the
alpha of the level before it, one with nothing in it under a level with bright texels (a night sky is dark
in the mean), and one with quite different colors, and the levels after it. A
picture that is dark has dark smaller levels and keeps them. A wrong answer costs only
sharpness or a little shimmer. Two things are left alone: levels under 4 texels a side, and the levels
of a file with `_arb`, of which only the ones with zero bytes go.

**The report.** Help > Report a problem has the pack's state (`report::add_part`): the files found, how
many are loaded, waiting, failed or without room, the loaded ones by format, the memory, how many went
up a second time, the smaller levels that are not used, and the most frequent reasons. It has no
file name and no folder. With Original it is not there.

**The dump** (Developer > Textures, `dev.dump_textures`) writes each texture that the game draws
as `<save folder>/texture-dump/<disc ID>/<name>.png`, each level a file, and leaves a file that
is there alone. It leaves out films: texels that the game writes again and again, a few frames
apart (the first frames of one are written, before it shows as a film). The dump is the game's
artwork. `tools/test_texture_pack.py` makes a test pack
from a dump, tinted by the kind of file. `tests/texture_pack_test.cpp` tests the names, the hash
and the decoders.

## Depth peeks

A game can read the EFB's depth from the CPU: a load from the EFB window (`0xC8000000`, x in
bits 2-11, y in bits 12-21, bit 22 set for Z; the SDK's `GXPeekZ`). Games use it for
visibility tests, such as whether a light is hidden behind geometry. It returned 0 for every
pixel, which such a test reads as "hidden". Colour reads (`GXPeekARGB`) still return 0.

The guest thread is up to a few frames ahead of the renderer, and a frame is drawn as one
batch, so it cannot be handed the EFB as it stands at its read. Instead:

- a read (the first of a run with no command between them, a "group") leaves a `PeekZ` marker
  in the command stream, through the same queue as view turns and draw tags (`efb_peek`,
  fifo.cpp), so the front end puts it into the batch at the right place among the draws;
- where the renderer reaches the marker it writes the EFB's depth into a pixel buffer as
  640x528 values of 24-bit Z, one sample per hardware pixel whatever the internal scale (the
  block's middle sample), behind a fence, and files it as a `PeekSnapshot` (render.h) at the
  end of the next batch, by which time the GPU is done with it. The values are written by a
  transform-feedback pass: one point per pixel, captured as a uint, with no rasterizing. That is
  a small GPU pass and, on the render thread, well under 0.1 ms to queue. Where the GL has
  buffer storage (4.4, or `ARB_buffer_storage`) the pixel buffers stay mapped (persistent and
  coherent), so filing a snapshot is a copy of 1.3 MB and never waits. Without it, each file
  maps the buffer with `glMapBufferRange`, which on a threaded driver waits for the driver's
  thread like `glReadPixels` below (several ms a frame in a busy scene). A depth blit down to
  640x528, and a depth read-back, were each
  tried first and each made the driver wait for the GPU tens of milliseconds. The pass that
  came next drew the values into a 640x528 colour target and read it with `glReadPixels` into
  the pixel buffer. On a driver that runs the GL on a thread of its own, that call waits until
  the driver's thread has done every call before it: in a busy scene, 7 ms and more a read, on
  the render thread, in either byte order. `GCN_PEEK_READPIXELS=1` uses that path again, to
  compare; `GCN_PEEK_VERIFY=1` runs both and counts the snapshots that differ (none should);
- a read is answered from the snapshot of the same group `kPeekLag` (3) frames earlier, taken
  as the GPU had drawn up to that point of the frame. The guest waits for the snapshot if
  the renderer is behind (`GCN_STALLS` counts it as finish), which in practice it is not.
  Before the first `kPeekLag` frames, or for a group the earlier frame did not have, a read is 0.
- under widescreen the draws are mapped sideways (`render_set_aspect`); the snapshot carries
  the maps of the scene's draws so far (one per viewport) and a read at guest pixel x is taken
  where the map put it.

So a read is the depth as the GPU had it, three frames ago: the same test made a few
frames late, which a light's visibility does not show. It cannot be the current frame's.
The value is a function of what the guest did and of how frames are drawn, not of timing, so
a replay repeats it. That holds only while the guest gets the real snapshot. Limits on the wait
(2 s for a frame taken off the queue and for a snapshot, 200 ms for the GPU) once gave a read of
0 when a busy PC built shaders, and the replay of such a run parted there. The guest now waits
for a live renderer however late it is; after 30 s (`kRendererGoneSeconds`) it goes on without
one, and says that a replay can part there. It does depend on the drawing: at a model's edge the depth at a pixel
can differ between internal scales, and the widescreen map moves the point read. Replays
compared at internal scales 1 and 4 stayed identical; at different aspect ratios the state can differ for
a frame while a test's result is changing, and what a game's hooks add to the picture (more
scenery on one PC than on another) moves it further. So in a netplay session, and in a replay of
one, every read is 0 (`neutral_host`). `GCN_EFB_PEEK=0` does the same for any run. A renderer with no GL depth read-back (ES) and the headless mode have none and
read 0.

`GCN_PEEKLOG=1` logs each read with its value, each marker with the draw it lies after, the
render thread's time for each snapshot and any wait the guest made for one.
