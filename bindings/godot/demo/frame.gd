## Phase-1 test: the coordinate seam, the frame loop, and a live emitter.
##
##   godot --headless --path bindings/godot res://demo/frame.tscn
##
## Exits 0 on pass, 1 on fail. Pass `-- --stay` to let it keep running.
extends Node3D

const Tone := preload("res://demo/tone.gd")

@onready var engine: BwaEngine = $BwaEngine
@onready var emitter: BwaEmitter = $Emitter
@onready var listener: Node3D = $Listener

var _fail := 0
var _frames := 0
var _finished_at := -1  # frame the `finished` signal landed on, -1 = never

# The frame-time check's state. This node runs BEFORE the engine in a frame, so what it reads at
# frame k is the time frame k-1's commit carried.
var _ft_prev := NAN        # the reading at the previous frame
var _ft_step := 0.0        # the real step the previous frame should have added: delta / its scale
var _ft_mark := NAN        # the built-in clock at the start of a real-time window
var _ft_mark_usec := 0
var _ft_builtin := NAN     # the last reading before a provider took over


func _check(cond: bool, msg: String) -> void:
	if not cond:
		push_error("frame: " + msg)
		_fail += 1


func _ready() -> void:
	# Ordering: BwaEngine must run its push+commit AFTER ordinary gameplay nodes, so the
	# transforms it samples are the ones this frame produced. Godot orders _process by
	# process_priority (lower runs first), which is what BwaEngine's default relies on.
	# Pin the semantics here rather than trusting the comment.
	_check(engine.process_priority > process_priority,
		"BwaEngine should default to a later process_priority than a plain node (%d vs %d)"
			% [engine.process_priority, process_priority])

	_check(engine.is_running(), "engine not running: %s" % engine.get_last_error())
	if not engine.is_running():
		_done()
		return

	_test_seam()
	_test_readbacks()
	_check(not engine.stamp_frame_time, "stamp_frame_time should default to off")
	_check(not engine.frame_time_provider.is_valid(), "frame_time_provider should default to empty")

	emitter.finished.connect(func() -> void: _finished_at = _frames)
	emitter.play_clip(Tone.write_ping("ping", 440.0, 0.30))
	# bwa_source_play only enqueues, so the raw is_playing readback is false for a frame or
	# two. The emitter counts a just-issued play as playing so this reads the obvious way.
	_check(emitter.is_playing(), "emitter should report playing right after play_clip")


func _test_seam() -> void:
	# Identity registration: Godot and room space share handedness and up axis, so a
	# position must pass through completely unchanged. Any flip here is a bug, not a
	# convention — this is the assertion that separates Godot's seam from Unity's.
	engine.registration = Transform3D.IDENTITY
	var p := Vector3(1.5, 0.8, -2.25)
	_check(engine.to_room_position(p).is_equal_approx(p),
		"identity registration must not move a position (got %v)" % engine.to_room_position(p))

	# A default-oriented node faces Godot -Z, which is room -Z. Round-trip the orientation
	# through the room quaternion and back to a direction.
	var facing := engine.to_room_orientation(Basis.IDENTITY) * Vector3(0, 0, 1)
	_check(facing.is_equal_approx(Vector3(0, 0, -1)),
		"identity basis should face room -Z, got %v" % facing)

	# Yawed +90 degrees about +Y, a node faces room -X. If the seam reversed the sense of
	# rotation (as the Unity binding must, because of its mirror) this would read +X and
	# still look perfectly self-consistent.
	var yawed := Basis(Vector3.UP, PI / 2)
	var facing90 := engine.to_room_orientation(yawed) * Vector3(0, 0, 1)
	_check(facing90.is_equal_approx(Vector3(-1, 0, 0)),
		"+90 deg yaw should face room -X, got %v" % facing90)
	_check(is_equal_approx(engine.to_room_yaw(yawed), -PI / 2),
		"to_room_yaw should agree with the facing direction, got %f" % engine.to_room_yaw(yawed))

	# Registration is the only thing that may move a position — so a translation must show
	# up verbatim, with no axis surprises.
	engine.registration = Transform3D(Basis.IDENTITY, Vector3(10, 0, 5))
	_check(engine.to_room_position(Vector3.ZERO).is_equal_approx(Vector3(10, 0, 5)),
		"registration translation should pass straight through")
	# ...but a direction must ignore the translation.
	_check(engine.to_room_direction(Vector3.FORWARD).is_equal_approx(Vector3(0, 0, -1)),
		"to_room_direction must not pick up the registration translation")
	engine.registration = Transform3D.IDENTITY


func _test_readbacks() -> void:
	var n := engine.get_channel_count()
	_check(n >= 4, "implausible channel count %d" % n)
	# Never hard-code 26: both arrays must follow the layout's own count.
	_check(engine.get_bus_levels().size() == n,
		"bus levels sized %d, expected the channel count %d" % [engine.get_bus_levels().size(), n])
	_check(engine.get_speakers().size() == n,
		"speaker array sized %d, expected the channel count %d" % [engine.get_speakers().size(), n])


# The time each frame's commit carries (BwaEngine.get_last_frame_time). Four things are pinned:
# by DEFAULT there is none (the frame time is opt-in); with stamp_frame_time on, the built-in
# clock adds exactly delta / time_scale per frame, including the frame in which a script changes
# the scale; over a window it tracks REAL time at any scale, 0 included (checked against the tick
# counter, so "forgot to divide" reads as half speed); and frame_time_provider replaces it, turns
# it off with NAN, gives it back, and is an opt-in by itself while the switch is off.
# NOT covered: WHICH commit was made. get_last_frame_time is BwaEngine's own record of the time
# it computed, so an engine node that made the other bwa_commit would pass all of this. Nothing
# public tells the two commits apart without rendered audio (only a Doppler source's pitch hears
# the time), and no call was added for a test's sake. The call site is one branch in
# BwaEngine::_process (bwa_engine_node.cpp).
func _test_frame_time(delta: float) -> void:
	var ft := engine.get_last_frame_time()
	var scale := Engine.time_scale   # nothing has changed it yet this frame: the scale `delta` was made with
	if _frames == 3:
		# Two commits have run with nothing set. This node runs before the engine, so turning
		# the switch on here makes frame 3's commit the first to carry a time.
		_check(is_nan(ft), "by default a commit should carry no time (%f)" % ft)
		engine.stamp_frame_time = true
	if (_frames >= 4 and _frames <= 70) or (_frames >= 81 and _frames <= 90):
		if _frames != 4 and _frames != 81:
			_check(is_finite(ft), "frame %d: the commit carried no time (%f)" % [_frames, ft])
			if _ft_step > 0.0:
				_check(absf((ft - _ft_prev) - _ft_step) < 1e-9,
					"frame %d: the frame clock moved %.6f s, the frame before was %.6f s of real time"
						% [_frames, ft - _ft_prev, _ft_step])
		_ft_prev = ft
		# 0 = a frame at scale 0: its delta says nothing, so there is no exact step to hold it to
		_ft_step = delta / scale if scale > 0.0 else 0.0

	match _frames:
		5, 26, 48:
			_ft_mark = ft
			_ft_mark_usec = Time.get_ticks_usec()
		25, 46, 68:
			# 20 frames at scale 1, then at 0.5, then at 0: each must read as the same real time
			# the tick counter saw. The bounds are wide (a headless frame is short and the two
			# readings sit at different places in it); half speed and a stopped clock are not close.
			var clock := ft - _ft_mark
			var real := float(Time.get_ticks_usec() - _ft_mark_usec) * 1e-6
			_check(clock > 0.7 * real - 0.004 and clock < 1.4 * real + 0.004,
				"frame %d: 20 frames at time_scale %.1f advanced the frame clock %.4f s in %.4f s of real time"
					% [_frames, scale, clock, real])
			# Changed HERE, ahead of the engine in this same frame: this frame's delta was still
			# made with the old scale, and the exact-step check above holds the engine to that.
			Engine.time_scale = 0.5 if _frames == 25 else (0.0 if _frames == 46 else 1.0)
		72:
			_ft_builtin = ft
			engine.frame_time_provider = func() -> float: return 1234.5
		74:
			_check(ft == 1234.5, "a frame_time_provider's time did not reach the commit (%f)" % ft)
			engine.frame_time_provider = func() -> float: return NAN
		76:
			_check(is_nan(ft), "a provider returning NAN should turn the frame time off (%f)" % ft)
			engine.frame_time_provider = func() -> String: return "soon"   # warns once, by design
		78:
			_check(is_nan(ft), "a provider returning a non-number should read as no time (%f)" % ft)
			engine.frame_time_provider = Callable()
		80:
			_check(is_finite(ft) and ft > _ft_builtin,
				"an empty provider should give the built-in clock back, still running (%f after %f)"
					% [ft, _ft_builtin])
		83:
			# The other order: changed AFTER the engine ran this frame (deferred calls flush after
			# every _process), so the next delta is already made with the new scale while the
			# engine last saw the old one. Only the tick counter can tell it which; the exact-step
			# check at frame 85 is what holds it to the right answer.
			Engine.set_deferred("time_scale", 0.25)
		87:
			Engine.time_scale = 1.0
		91:
			engine.stamp_frame_time = false
		93:
			_check(is_nan(ft), "stamp_frame_time off again should commit with no time (%f)" % ft)
			engine.frame_time_provider = func() -> float: return 77.25
		95:
			_check(ft == 77.25,
				"a frame_time_provider should be an opt-in by itself, switch off (%f)" % ft)
			engine.frame_time_provider = Callable()
		97:
			_check(is_nan(ft), "provider cleared and the switch off: no time again (%f)" % ft)


func _process(delta: float) -> void:
	_frames += 1
	_test_frame_time(delta)

	# Orbit the emitter around the listener so the push path is doing real work.
	var t := float(_frames) * delta
	emitter.position = Vector3(cos(t) * 2.0, 1.2, sin(t) * 2.0)
	listener.position = Vector3.ZERO

	if _frames == 10:
		# The regression this guards: a two-state was-playing/is-playing edge detector sees
		# "not playing" in the enqueue window right after play and fires `finished` on frame
		# one, while the sound is about to start. Ten frames is well inside the 0.30 s ping.
		_check(_finished_at == -1,
			"`finished` fired spuriously on frame %d, before the ping could end" % _finished_at)
		_check(engine.get_active_voices() >= 1,
			"expected an active voice while the ping plays, got %d" % engine.get_active_voices())

	# The 0.30 s ping is long done by frame 120 even at a slow headless tick.
	if _frames == 120:
		_check(not emitter.is_playing(), "one-shot should have ended by now")
		_check(_finished_at != -1, "the `finished` signal never fired")
		# Phase 2 of the finished contract: an explicit stop is NOT an end. Play a LOOP (which
		# can never end by itself), stop it, and `finished` must stay quiet - the regression
		# here fired it on every stop once the state reset was lost in a refactor.
		_finished_at = -1
		emitter.loop = true
		emitter.play_clip(Tone.write_ping("ping", 440.0, 0.30))

	if _frames == 160:
		_check(emitter.is_playing(), "the loop should be running before the stop")
		emitter.stop()

	if _frames >= 220:
		_check(not emitter.is_playing(), "the loop should be silent after stop()")
		_check(_finished_at == -1,
			"stop() fired `finished` (frame %d) - an explicit stop is not an end" % _finished_at)
		_done()


func _done() -> void:
	print("frame: ", "PASS" if _fail == 0 else "FAIL (%d)" % _fail)
	if not "--stay" in OS.get_cmdline_user_args():
		get_tree().quit(0 if _fail == 0 else 1)
