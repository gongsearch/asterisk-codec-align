# res_codec_align – no transcoding when both parties share a codec

**An Asterisk module (no core patch) that re-negotiates bridged two-party calls to a common codec, so Asterisk
does not transcode – speech quality first. While transcoding stays, it keeps DTX legs filled with comfort noise,
and it samples the RTCP call quality of every PJSIP channel.** Asterisk 18+, tested with 24.0.0 (Debian 13,
x86_64); GPL-2.0.

## Part of a set

Five repositories for Asterisk 24 that are used together on a production system (VoLTE and SIP trunks, DECT
phones, softphones). Each one also works on its own; [asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice)
builds, tests and installs all of them with one script.

[![build](https://github.com/gongsearch/asterisk-codec-align/actions/workflows/build.yml/badge.svg)](https://github.com/gongsearch/asterisk-codec-align/actions/workflows/build.yml)
(every push: Asterisk 24.0.0 with the whole set built and tested)

| Repository | What it adds |
|---|---|
| [asterisk-amr](https://github.com/gongsearch/asterisk-amr) (branch `asterisk-24`) | AMR and AMR-WB: transcoding and pass-through, the complete RFC 4867 payload format, redundancy and CMR rate adaptation |
| [asterisk-evs](https://github.com/gongsearch/asterisk-evs) (branch `asterisk-24`) | 3GPP EVS (the VoLTE codec): transcoding and pass-through, channel-aware mode, CMR, EVS AMR-WB IO <-> AMR-WB |
| [asterisk-opus](https://github.com/gongsearch/asterisk-opus) (branch `asterisk-24`) | open-source Opus transcoding with libopus 1.6: FEC, DRED, deep PLC, FEC adapted to the reported loss |
| [asterisk-plc](https://github.com/gongsearch/asterisk-plc) | packet loss concealment for G.711 and G.722 |
| **asterisk-codec-align** (this repository) | re-INVITEs bridged call legs to a common codec, so Asterisk does not transcode; comfort noise for DTX legs, RTCP quality samples |
| [asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice) | `compile.sh`: builds, tests and installs Asterisk 24 with all five |

**Packet loss across the set:** every decoder conceals lost packets itself (no jitter buffer needed), so
Asterisk's `genericplc` can stay off.

| Codec | Recovery and concealment |
|---|---|
| Opus | in-band FEC of the next packet, then Deep REDundancy (DRED, up to 1 s from later packets), then the neural deep PLC of libopus; the FEC strength follows the loss the peer reports via RTCP |
| EVS | redundant frames (switched on by the reported loss; partial copies of a peer's channel-aware mode are used), then the concealment of the 3GPP decoder; comfort noise in DTX pauses |
| AMR, AMR-WB | redundant frames (RFC 4867, switched on by the reported loss), then the concealment of the OpenCORE decoder; CMR asks the peer for a lower bit rate (against congestion) |
| G.711, G.722 | waveform substitution in the spirit of ITU-T G.711 Appendix I, at 8 and 16 kHz |

Which protection pays off at which loss was measured with ViSQOL: [measured speech quality](https://github.com/gongsearch/asterisk-hd-voice#measured-speech-quality).

## What this repository contains

| File | Purpose |
|---|---|
| `res_codec_align.c` | the module (copy it into `res/` of the Asterisk source tree) |
| `tests/align_test.sh` | live test calls against a running Asterisk |

## Features

* **Codec alignment:** when a bridge holds two PJSIP channels with different audio codecs, the leg(s) are
  re-INVITEd to the best codec both can use; the bridge can then become a native RTP bridge ([details](#what-it-does)).
* **Speech quality first:** never to a codec worse than the worse of the two in use; ranking by speech quality,
  configurable with `CODEC_ALIGN_ORDER` ([details](#speech-quality-first)).
* **Safe re-INVITEs:** only to codecs the device listed in its own SDP (trunks with `CODEC_ALIGN=any`: every
  allowed codec, since an answerer lists only its pick); waits for the ACK of an incoming call
  (RFC 3261); a rejection (488) ends the round at once and the next candidate is tried, at most three rounds.
* **Translation paths repaired** after the re-INVITE (stale translators, ASTERISK-22366)
  ([details](#translation-paths-after-the-re-invite)).
* **Comfort noise while transcoding stays:** a fixed 20 ms jitter buffer on legs with DTX (EVS, AMR, Opus)
  ([details](#comfort-noise-while-transcoding-evsamropus-dtx)).
* **Call quality samples:** the RTCP statistics of every PJSIP channel every 2 s in `QOS_RTCP`, for logging at
  hangup ([details](#call-quality-samples-qos_rtcp)).
* **Result hook:** the final codecs of both legs written to a dialplan function (e.g. func_odbc) as soon as the
  module is done, to show them while the call runs ([details](#result-hook-codec_align_hook)).
* **Offered codecs:** the audio codecs of every incoming INVITE / re-INVITE offer, names and order as in the
  peer's SDP (also codecs Asterisk does not know), in `SDP_OFFER` / `SDP_REOFFER` - e.g. to collect what a trunk
  offers and find candidates for `allow=` ([details](#offered-codecs-sdp_offer)).
* **Opt-in per endpoint** (`CODEC_ALIGN=yes`, or `any` for trunks that accept codec re-INVITEs), every decision
  logged as NOTICE.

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
   re-negotiated to – a leg is only re-INVITEd to a codec its device listed in its own SDP (offer or answer;
   read from the send payload types of its RTP instance). A softphone set to Opus only answered a re-INVITE
   to G.722 with an SDP without codecs, and the call had no audio afterwards. An answerer often lists only the
   codec it picked (a German VoLTE trunk answered our offer with EVS only, although it accepts a re-INVITE to
   G.722), so for trunks that handle codec re-INVITEs set `CODEC_ALIGN=any`: such a leg may be re-INVITEd to
   every codec allowed on its endpoint,
3. sends a re-INVITE with only that codec to the leg(s) that use another one
   (`PJSIP_MEDIA_OFFER(audio)` + `PJSIP_SEND_SESSION_REFRESH()`).

If a re-INVITE is rejected (the device does not really support the codec), the call continues unchanged,
and the next candidate is tried (at most three rounds per bridge). On an incoming call the module first waits (at most
5 s) for the peer's ACK to our 200 OK – before it a re-INVITE is not allowed (RFC 3261 14.1); o2 takes 1.6 s. A round ends when the codecs match or when the
re-INVITE got its final response (read from the session's INVITE transaction, so a rejection costs milliseconds,
not the whole round), at the latest after 8 s – through a mobile network, the answer can take a few seconds. When both legs use
the same codec, the bridge typically becomes a native RTP bridge.

### Translation paths after the re-INVITE

After a re-INVITE, chan_pjsip keeps the channel's old read/write format and builds a path from the new wire
codec to it, and the bridge never redoes its format setup (ASTERISK-22366). A `simple_bridge` (no native RTP
bridge, e.g. because the DTMF modes differ, as with a trunk) would then keep transcoding G.722 -> EVS ->
G.722 although both legs use G.722. Worse, `ast_set_read_format()` keeps a stale translator when format and
wire format already match. So for 3 s after the codecs agree, the module redoes the bridge's format setup
(`ast_channel_make_compatible()`), drops stale translators and lets the bridge re-evaluate its technology.

### Speech quality first

Avoiding transcoding is never worth worse audio. A transcoded call sounds like the worse of its two codecs,
so only codecs ranked at least as high as that one (in `CODEC_ALIGN_ORDER`) are candidates. EVS <-> G.722
can become EVS, AMR-WB or G.722, but never G.711: if the leg rejects G.722, the call keeps transcoding
EVS <-> G.722 instead of falling back to narrowband. A codec missing from the ranking counts as worst.

Only legs whose endpoint sets `CODEC_ALIGN=yes` (or `any`) are re-INVITEd. Leave it off for trunks unless you
know the provider handles re-INVITEs with a codec change (some do not); for such a trunk use `any` (see above).

## Configuration

`pjsip.conf`, on the endpoints of your phones (and trunks that accept codec re-negotiation):

	[1000]
	type = endpoint
	set_var = CODEC_ALIGN=yes
	allow = !all,g722,alaw,ulaw

	[my-trunk]   ; a provider that accepts codec re-INVITEs
	type = endpoint
	set_var = CODEC_ALIGN=any

Optional ranking, best first (`[globals]` in `extensions.conf`, or a channel variable):

	CODEC_ALIGN_ORDER = evs,opus,g719,siren14,slin16,amrwb,g722,siren7,speex16,alaw,ulaw,amr,g726,ilbc,g729,gsm

That is also the default. The ranking is both the preference and the quality scale used by the
floor above. The default is ordered by speech quality, in bands:

- fullband/super-wideband: EVS and Opus (both up to 20 kHz audio and robust against loss) first, then G.719
  (20 kHz), Siren14 (14 kHz) and uncompressed 16 kHz audio (`slin16`);
- wideband (7 kHz): AMR-WB, G.722, Siren7, Speex16;
- narrowband (3.4 kHz): G.711 (alaw before ulaw), AMR (12.2 kbit/s at best), G.726, iLBC, G.729, GSM.

Only codecs that both legs negotiated and that Asterisk can transcode are ever chosen, so entries for codecs
that are not loaded do no harm. Put your own preference first if it differs (e.g. G.722 before AMR-WB).

### Comfort noise while transcoding (EVS/AMR/Opus DTX)

Mobiles send EVS/AMR-WB with DTX: during speech pauses only a SID frame every 160-240 ms. A translator produces
output only for input, so a G.722/G.711 leg got 20 ms of comfort noise and then ~220 ms of nothing (measured:
583 packets in 45 s instead of 2250). When transcoding stays, the module therefore switches on a fixed 20 ms
jitter buffer (`JITTERBUFFER(fixed)=20`) on the leg with DTX (EVS, AMR-WB, AMR, Opus): every missing 20 ms slot becomes
an interpolated frame, and the EVS/AMR decoders of asterisk-evs/asterisk-amr generate comfort noise (or
conceal a loss) from their CNG state; for Opus the decoder of [asterisk-opus](https://github.com/gongsearch/asterisk-opus)
(branch `asterisk-24`). Result: one packet every 20 ms on the other leg. The adaptive jitter buffer
does not work here: it stops interpolating after 10 frames (`max_contig_interp`, hard-coded in `abstract_jb.c`).

Not used when both legs share a codec (it would prevent the native RTP bridge). Size: 20 ms by default
(`CODEC_ALIGN_DTXFILL=<ms>` on the endpoint sets another one, e.g. 40 behind a jittery link). Measured with a real EVS
DTX stream from a mobile plus 0-30 ms of jitter: 20, 40 and 60 ms gave the same continuity and the same speech quality
(median 33.5 dB against the reference), 20 ms with 60 ms less delay than 60 ms; a VoLTE trunk leg showed 0-0.1 ms of
jitter. Needs `func_jitterbuffer.so` loaded (`modules.conf` with `autoload=no`: `load => func_jitterbuffer.so`).
Disable with `CODEC_ALIGN_DTXFILL=no` (channel variable, e.g. `set_var` on the endpoint). Note: some mobiles
code their SID frames almost silent (noise suppression; the 3GPP reference decoder gives about -95 dBFS) –
then the pauses stay quiet, but the stream is continuous.

### Call quality samples (QOS_RTCP)

Every 2 s the module stores the RTCP statistics of every PJSIP channel in its channel variable `QOS_RTCP` (the format of
`CHANNEL(rtcp,all)`: lost packets ours/reported by the peer `lp`/`rlp`, jitter, `rtt`, media experience score
`rxmes`/`txmes`). A hangup handler can log the last sample of a call: read at hangup, the media session is often gone
already (after the peer's BYE), while channel variables live until the channel is destroyed. Example:

	exten => s,1,Set(CHANNEL(hangup_handler_push)=log-qos,s,1)
	[log-qos]
	exten => s,1,Set(ODBC_QOS(${UNIQUEID})=${CHANNEL(name)},${QOS_RTCP})
	 same => n,Return()

### Result hook (CODEC_ALIGN_HOOK)

The final codecs of a call are known only once the module is done with the bridge (a second or so after the answer,
when a re-INVITE was needed) - too late for the dialplan, which runs at the answer or at the hangup. To show them while
the call is running (e.g. in a call list), set `CODEC_ALIGN_HOOK` on a leg to a dialplan function. When the module is
done (the legs aligned, already used the same codec, or transcoding stays) it writes that function with
`<codec of this leg>,<codec of the other leg>`. The variable is expanded when it is set; the function is called without
a channel, so it must not need one (func_odbc is fine). Example, on the called leg from a `Dial()` `U()` subroutine:

	[rtp]
	exten => s,1,Set(CODEC_ALIGN_HOOK=ODBC_CODEC_LIVE(${ARG1}))
	 same => n,Return()

	; func_odbc.conf
	[CODEC_LIVE]
	dsn=asterisk
	writesql=update call_codec set CODEC_B_LIVE='${SQL_ESC(${VAL1})}', CODEC_A_LIVE='${SQL_ESC(${VAL2})}' where CALLID='${SQL_ESC(${ARG1})}'

The hook runs again after a transfer (new bridge). Bridges with a non-PJSIP leg (e.g. Local channels) are left alone,
so there is no result for them.

### Offered codecs (SDP_OFFER)

The dialplan cannot read the SDP of an INVITE: `CHANNEL(audionativeformat)` only shows the negotiated formats,
without the codecs the endpoint does not allow - exactly the ones worth knowing about. So for every incoming PJSIP
INVITE with an SDP offer the module sets, before the dialplan starts:

- `SDP_OFFER`: the audio codecs of the initial INVITE, comma-separated, in the peer's order, as `name/rate[/channels]`
  from its `rtpmap` lines (static payload types without `rtpmap` by RFC 3551, e.g. `PCMA/8000`), e.g.
  `opus/48000/2,G722/8000,PCMA/8000,PCMU/8000,GSM/8000,telephone-event/48000,telephone-event/8000`;
- `SDP_REOFFER`: the same for the last re-INVITE offer of the peer.

Example: keep every offer of the trunks in SQLite (func_odbc, `;` instead of `,` because func_odbc splits values at
commas; in `extensions.conf` a `;` must be escaped):

	[from-trunk]
	exten => _X.,1,GosubIf($["${SDP_OFFER}"!=""]?log-offer,s,1(${UNIQUEID},offer,${REPLACE(SDP_OFFER,\,,\;)}))

	[log-offer]
	exten => s,1,Set(ODBC_OFFER(${CHANNEL(endpoint)},${ARG1},${ARG2})=${ARG3})
	 same => n,Return()

	; func_odbc.conf
	[OFFER]
	dsn=asterisk
	writesql=insert into trunk_offers values(datetime('now','localtime'),'${SQL_ESC(${ARG1})}','${SQL_ESC(${ARG2})}','${SQL_ESC(${ARG3})}','${SQL_ESC(${VAL1})}')

A view then gives the distinct codecs per trunk (`CREATE TABLE trunk_offers(TS, ENDPOINT, CALLID, KIND, CODECS)`):

	CREATE VIEW trunk_codecs AS
	WITH RECURSIVE split(endpoint, ts, kind, codec, rest) AS (
	  SELECT ENDPOINT, TS, KIND, '', CODECS || ';' FROM trunk_offers
	  UNION ALL
	  SELECT endpoint, ts, kind, substr(rest, 1, instr(rest, ';') - 1), substr(rest, instr(rest, ';') + 1)
	  FROM split WHERE rest <> '')
	SELECT endpoint, codec, count(*) AS offers, min(ts) AS first_seen, max(ts) AS last_seen,
	       group_concat(DISTINCT kind) AS kinds
	FROM split WHERE codec <> '' GROUP BY endpoint, codec;

Re-INVITE offers can be logged in a hangup handler (`SDP_REOFFER`). Comparing the view with
`PJSIP_ENDPOINT(<trunk>,allow)` shows the candidates; the trunk's answer to our own offer lists only its pick, so
only incoming offers show what a trunk can do.

### DTMF: needed for a native RTP bridge

Once both legs share a codec, Asterisk can switch the bridge to `native_rtp`, but only if both legs send DTMF
the same way. With a phone on SIP INFO and a trunk on RFC 4733 (RTP events), native RTP is refused ("local
bridge or DTMF is not compatible"); the call stays a `simple_bridge`. That is fine for audio quality – after
the alignment the module removes all translation, frames are passed through unchanged – but costs a little
CPU and latency. For native bridges to trunks:

- Phones: send DTMF as **RFC 2833/4733 only**. Turn SIP INFO DTMF **off**: some phones (seen on a Snom M700)
  send both when both are enabled, and Asterisk accepts SIP INFO whatever `dtmf_mode` says, so every digit
  arrives twice (IVR and voicemail menus jump). The phone's SDP must contain `telephone-event`.
- Endpoints: `dtmf_mode = rfc4733`, or `auto_info` (RFC 4733 when `telephone-event` is negotiated, else SIP
  INFO).

Check with the `dtmf` log level (`logger add channel /tmp/dtmf.log dtmf,notice`): each key must appear once
(`DTMF end '1' received ...`), and no SIP INFO requests in `pjsip set logger`.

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
Real devices (Asterisk 24.0.0): a Snom M700 DECT base (G.722) calling mobiles through a German SIP trunk that
answers EVS: the trunk leg was re-INVITEd to G.722 within a second, no translation left, `native_rtp` after
both sides used RFC 2833 DTMF. A baresip softphone (EVS/AMR-WB/Opus/G.722) calling the DECT phones: re-INVITEd
to G.722. Not yet tested against many devices; a device that drops the call on a rejected re-INVITE would be
a problem (RFC 3261/3264 keep the session in that case).

## Log messages

Every decision and its outcome is logged as NOTICE (e.g. the `messages` log channel):

	codec_align: PJSIP/8900-00000003 uses evs, PJSIP/1000-00000004 uses g722 -> re-INVITE PJSIP/8900-00000003 to g722
	codec_align: PJSIP/8900-00000003 and PJSIP/1000-00000004 now both use g722 (re-INVITE accepted)

Other outcomes: `re-INVITE to <codec> not accepted` (the next candidate is tried), `giving up after 3
re-INVITE rounds, transcoding stays`, and `no common codec at least as good as <codec> reachable,
transcoding stays`. When transcoding stays on a DTX leg: `jitter buffer on (fixed 20 ms; evs DTX -> comfort noise
while transcoding to g722)`. Calls where both
legs already use the same codec are logged at debug level 1 only.

## Test

`tests/align_test.sh` (with `sip_amr_test.py` and `uas.py` from asterisk-amr's `tests/`): a caller offering
EVS/AMR-WB/G.722/G.711 calls a test UAS that answers G.722 only; it shows both legs' codecs, the transcoding
paths and the bridge technology (`native_rtp` after the re-INVITE).
`AMR_TEST_CALLEE_OFFER=g722 align_test.sh evspcma g722` checks the quality floor: the caller offers EVS and G.711 but no G.722, so it
must stay EVS <-> G.722 (transcoding) instead of both legs going to G.711.
`AMR_TEST_DIAL_OPTS` adds Dial options. Check `core show channel` after the re-INVITE: neither leg may
show a `ReadTranscode`/`WriteTranscode` path.

## License

GPL version 2 (it links against Asterisk), see `LICENSE`.
