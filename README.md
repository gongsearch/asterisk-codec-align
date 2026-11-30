# res_codec_align – no transcoding when both parties share a codec

An Asterisk module that re-negotiates (re-INVITEs) internal call legs to a common codec after a
two-party call has been bridged, so Asterisk does not transcode when both parties could talk directly.

## The problem

Asterisk answers an incoming call with the codecs of the caller's offer before it knows which codec
the called party will use. `codec_prefs_outgoing_answer` is documented as "reserved for future
functionality" and has no effect (Asterisk 24), and `PJSIP_MEDIA_OFFER()` does not change the answer on
the incoming leg. The simple bridge keeps the audio formats of both legs on purpose.

Example: a softphone offering EVS, AMR-WB, G.722 calls a DECT phone with G.722 only. The softphone is
answered with EVS, the DECT phone with G.722, and Asterisk transcodes EVS <-> G.722 for the whole call –
although both could use G.722.

## What it does

When a bridge holds exactly two PJSIP channels in state Up that use different audio codecs, the module

1. takes the codecs allowed on both endpoints (`PJSIP_ENDPOINT(<endpoint>,allow)`),
2. picks the best of them according to `CODEC_ALIGN_ORDER` that every leg either already uses or may be
   re-negotiated to,
3. sends a re-INVITE with only that codec to the leg(s) that use another one
   (`PJSIP_MEDIA_OFFER(audio)` + `PJSIP_SEND_SESSION_REFRESH()`).

If a re-INVITE is rejected (the device does not really support the codec), the call continues unchanged,
and the next candidate is tried after 1.5 s (at most three rounds per bridge). When both legs use the same
codec, the bridge typically becomes a native RTP bridge.

Only legs whose endpoint sets `CODEC_ALIGN=yes` are re-INVITEd. Leave it off for trunks: their codec was
chosen by the provider, and some providers do not like re-INVITEs.

## Configuration

`pjsip.conf`, on the endpoints of your phones (not on trunks):

	[1000]
	type = endpoint
	set_var = CODEC_ALIGN=yes
	allow = !all,g722,alaw,ulaw

Optional ranking, best first (`[globals]` in `extensions.conf`, or a channel variable):

	CODEC_ALIGN_ORDER = evs,opus,amrwb,g722,siren14,g719,siren7,slin16,speex16,alaw,ulaw,g726,gsm,ilbc,g729,amr

That is also the default. Log lines appear at verbosity 3 (`codec_align: ... -> re-INVITE ... to g722`).

## Build

The module needs no changes to Asterisk. Copy it into the Asterisk 18+ source tree and build:

	cp res_codec_align.c /usr/src/asterisk-24.0.0/res/
	cd /usr/src/asterisk-24.0.0
	make menuselect.makeopts && make
	sudo install -m 755 res/res_codec_align.so /usr/lib/asterisk/modules/
	asterisk -rx "module load res_codec_align.so"

With `autoload=no`, add `load => res_codec_align.so` to `modules.conf`.

## Tested

Asterisk 24.0.0: a caller offering EVS/AMR-WB/G.722/G.711 calling a G.722-only callee was answered with
EVS, re-INVITEd to G.722 after bridging, and the bridge switched from `simple_bridge` (transcoding) to
`native_rtp`. Re-INVITE rejections (488) lead to the next candidate.
Not yet tested against many real devices; a device that drops the call on a rejected re-INVITE would be a
problem (RFC 3261/3264 keep the session in that case).

## Log messages

Every decision and its outcome is logged as NOTICE (e.g. the `messages` log channel):

	codec_align: PJSIP/8900-00000003 uses evs, PJSIP/1000-00000004 uses g722 -> re-INVITE PJSIP/8900-00000003 to g722
	codec_align: PJSIP/8900-00000003 and PJSIP/1000-00000004 now both use g722 (re-INVITE accepted)

Other outcomes: `re-INVITE to <codec> not accepted` (the next candidate is tried), `giving up after 3
re-INVITE rounds, transcoding stays`, and `no common codec reachable, transcoding stays`. Calls where both
legs already use the same codec are logged at debug level 1 only.

## Test

`tests/align_test.sh` (with `sip_amr_test.py` and `uas.py` from asterisk-amr's `tests/`): a caller offering
EVS/AMR-WB/G.722/G.711 calls a test UAS that answers G.722 only; it shows both legs' codecs, the transcoding
paths and the bridge technology (`native_rtp` after the re-INVITE).

## License

GPL version 2 (it links against Asterisk), see `LICENSE`.
