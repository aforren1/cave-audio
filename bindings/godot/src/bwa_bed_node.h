/* BwaBed — a world-locked ambisonic soundfield decoded straight to the speakers.
 *
 * A Node, not a Node3D: a bed has no position. It has an ORIENTATION, which is a different
 * thing — it turns the whole field, for lining a capture up with the scene or levelling one
 * that was not captured upright.
 *
 * A bed is a voice like any other (same pool, same steal priority, same groups, same
 * fades), so those controls mirror the source ones. Occlusion, directivity, spread and
 * distance do not apply, and are absent rather than inert.
 */
#pragma once

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include "bw_audio.h"
#include "bwa_client.h"

namespace godot {

class BwaEngine;

class BwaBed : public Node, public BwaEngineClient {
	GDCLASS(BwaBed, Node)

public:
	/* AmbiX (ACN/SN3D) is the modern convention; FuMa is legacy B-format (WXYZ, MaxN, W at
	 * -3 dB), converted at load so downstream a FuMa bed IS an AmbiX bed. */
	enum Format { FORMAT_AMBIX = 0, FORMAT_FUMA = 1 };

	BwaBed() = default;
	~BwaBed() override = default;

	void _ready() override;
	void _process(double delta) override;
	void _exit_tree() override;

	void set_clip(const String &p) { clip = p; }
	String get_clip() const { return clip; }
	void set_format(Format f) { format = f; }
	Format get_format() const { return format; }
	void set_loop(bool v) { loop = v; }
	bool get_loop() const { return loop; }
	void set_autoplay(bool v) { autoplay = v; }
	bool get_autoplay() const { return autoplay; }
	/* Opt-in async load (bwa_sound_acquire_async). A bed is the common case for it: a
	 * soundfield is 4 to 16 channels of long recording, and a mid-session scene change should
	 * not stall the frame on the decode. The bed binds at once and stays silent until the data
	 * lands, then plays from the top. OFF by default, like BwaEmitter's. */
	void set_async_load(bool v) { async_load = v; }
	bool get_async_load() const { return async_load; }
	/* True between an async play and its data landing. */
	bool is_loading() const;
	void set_gain(float g);
	float get_gain() const { return gain; }
	void set_priority(int p);
	int get_priority() const { return priority; }
	void set_group(int g);
	int get_group() const { return group; }
	void set_paused(bool p);
	bool get_paused() const { return paused; }
	/* The onset envelope, BwaSource::set_onset_ramp's rules: on (the default), every play fades the
	 * whole field in over a fixed 5 ms raised cosine; off plays the bed's channels verbatim from the
	 * start sample. Methods, not a property (an experimental condition, not scene data); survives a
	 * play and is replayed if the bed is re-created. */
	void set_onset_ramp(bool on);
	bool get_onset_ramp() const { return onset_ramp; }

	/* Yaw/pitch/roll in RADIANS, in SCENE terms. Yaw 0 puts the field's front along Godot
	 * world +Z, and positive yaw turns it toward +X, the sense of Node3D.rotation.y. The field
	 * is world-locked: a moved room_origin turns it with the scene. Positive pitch tilts its
	 * front up; positive roll tilts its top toward its right. Pitch and roll pass through
	 * unchanged, which is exact under a level origin. Under the default identity registration
	 * this is the room-frame value it always was. Glides at about one turn a second, so it is
	 * safe to animate. */
	void set_orientation(const Vector3 &ypr);
	Vector3 get_orientation() const { return orientation; }
	/* Yaw that points the field's front where a node faces (its -Z), in scene terms. Resets
	 * pitch and roll. */
	void set_yaw_from_basis(const Basis &b);

	void play();
	void play_clip(const String &p);
	/* Sample-accurate start against the engine's dsp clock: BwaEngine.get_dsp_time_frames() + n.
	 * The bed twin of BwaEmitter::play_at, on bwa_bed_play_at — a separate ABI call because
	 * the asset check runs the other way round (a bed wants the multichannel file the source
	 * form refuses). */
	void play_at(const String &p, int64_t start_sample);
	/* Intro then looping body inside one soundfield file: [0, loop_beg) plays once,
	 * [loop_beg, loop_end) repeats. 0/0 loops the whole clip. */
	void play_loop(const String &p, int64_t loop_beg, int64_t loop_end);
	/* A scheduled stop on the same dsp clock. It fires `finished`, like BwaEmitter::stop_at:
	 * a scheduled stop is an arranged ending, and the caller wants to know when it landed. */
	void stop_at(int64_t stop_sample);
	void stop();
	void fade_to(float target, float seconds);
	void fade_out(float seconds);
	/* Unit in the name; see BwaEmitter::seek_frames for why a bare seek() is a trap. */
	void seek_frames(int64_t frame);
	void seek_seconds(double seconds);
	/* Bound playback to [start, end) of the soundfield; end 0 means the asset end. A looping
	 * bed wraps back to `start` (and emits `looped`); a one-shot ENDS at `end` exactly as it
	 * would at the asset end (and emits `finished`).
	 *
	 * Call it AFTER a play: the bounds resolve against the bound asset, and any play resets the
	 * region. It does not move the playhead, so a region set mid-play takes effect at the next
	 * boundary. An `end` at or below `start` (and not 0) is refused.
	 *
	 * Named for the unit for the same reason seek_frames is. */
	/* Every time-valued argument on this class is refused, with a warning, if it is NEGATIVE. They
	 * all reach the ABI unsigned, so a negative becomes an enormous positive instead of an error:
	 * -1 frames is 1.8e19, which schedules for never and looks exactly like nothing happening.
	 * See bwa_guard.h. */
	void set_region_frames(int64_t start_frame, int64_t end_frame);
	void set_region_seconds(double start_seconds, double end_seconds);
	/* True while a play is outstanding, which INCLUDES the frame or two before the audio thread has
	 * consumed it and the whole window a play spends held on an async decode. Same rule as
	 * BwaEmitter::is_playing; see the definition. */
	bool is_playing() const;
	int64_t get_playhead_frames() const;
	double get_playhead_seconds() const;

	/* Called by BwaEngine on ITS teardown while this bed still lives (see bwa_client.h). */
	void engine_gone() override;

	/* --- the event feed, driven by BwaEngine (see bwa_engine_node.h's bed registry) --------
	 * A bed IS a voice, so bwa_poll_ended and bwa_poll_looped report bed handles like any
	 * other and these mirror BwaEmitter::notify_ended / notify_looped exactly. They are not
	 * overrides: BwaBed is a Node, not a BwaSource, because a bed has no position — so the
	 * engine keeps a second registry for beds rather than pretend one is a source. */
	void notify_ended();
	void notify_looped();
	/* Run by BwaEngine after the commit AND after both drains: it closes the play window (see
	 * the states below) from bwa_bed_is_playing, which then describes the same frame. */
	void post_commit();
	/* BwaEngine::group_stop / stop_all stopped this bed. Same rule as stop(): `finished` stays
	 * silent for it, so arm the latch that eats the core's report of that stop. */
	void on_stopped_externally();
	/* The native handle, for BwaEngine's handle -> node route. 0 when the create failed. */
	bwa_bed native_handle() const { return bed; }

protected:
	static void _bind_methods();

private:
	bool begin(const String &p, bwa_sound *out);
	void push_orientation();

	BwaEngine *owner = nullptr;
	bwa_bed bed = 0;

	String clip;
	Format format = FORMAT_AMBIX;
	bool loop = true;
	bool autoplay = true;
	bool async_load = false;
	bwa_sound playing_snd = 0; /* the handle play_clip bound, for the readiness probe */
	float gain = 1.0f;
	int priority = 128;
	int group = 0;
	bool paused = false;
	bool onset_ramp = true; /* the 5 ms onset envelope; see set_onset_ramp */
	Vector3 orientation;
	Vector3 pushed_orientation;
	uint32_t pushed_reg_gen = 0; /* the registration the last push went through */

	/* `finished` has BwaEmitter's ONE feed: the core's completion EVENT, which BwaEngine drains
	 * and routes to notify_ended(). The core posts it once per play whether the soundfield ran
	 * out (a non-loop end, a region's end) or a stop landed (stop / stop_at / fade_out /
	 * group_stop / stop_all). stop() / fade_out() / a group stop arm `end_fired` to keep
	 * Godot's silent-stop contract; stop_at() arms nothing, so its report goes through.
	 *
	 * The three states are BwaEmitter's, and they are load-bearing in both directions. PENDING
	 * absorbs the play WINDOW: bwa_bed_play only ENQUEUES and bwa_bed_is_playing is a per-block
	 * republish, so for a frame or two after a play the bed honestly reads "not playing", and a
	 * bare seen-it-playing flag would read that as an end. IDLE absorbs the HALT window: a stop
	 * is enqueued too, so the bed keeps reading as playing for a block after stop() was told
	 * about it, and only a fresh play leaves IDLE. */
	enum State { IDLE, PENDING, PLAYING };
	State state = IDLE;
	int pending_frames = 0;
	/* The core is HOLDING this play: it did not bind, so the bed honestly reads "not playing"
	 * until the decode lands. Both non-binding answers set it - still decoding, and a decode that
	 * already failed - because everything that turns on it (the duplicate-end latch, the failure
	 * report, is_loading) is really asking "has this play bound yet", and a failed one never will.
	 * It stays off on the synchronous path, where the readiness probe would clear bwa_last_error
	 * every frame for an answer that is always true. */
	bool pending_async = false;
	String pending_path; /* what begin() was handed, for the failure message */
	/* A play can be DROPPED (a full command ring), and that posts no completion. Past this many frames the readback is taken at its word and the claim
	 * dropped, silently: not knowing whether a bed ended is not knowing that it did. */
	static constexpr int PENDING_GRACE = 4;
	/* The silent-stop latch. stop() / fade_out() / a group stop (on_stopped_externally) arm it,
	 * and it eats the ONE report the core sends for that play: the stop's own, or the natural
	 * end the stop's fade met in the same block. Cleared by the next play that BINDS, so it can
	 * never eat a LATER end - and a play still HELD on an async decode has not bound, so it does
	 * not clear it (see begin(): the core has not bumped play_seq for a held play, so the stopped
	 * play's report is still deliverable and the latch is all that stands in its way). */
	bool end_fired = false;
};

} // namespace godot

VARIANT_ENUM_CAST(godot::BwaBed::Format);
