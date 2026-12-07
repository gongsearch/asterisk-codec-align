/*
 * res_codec_align: avoid transcoding in two-party bridges (2026-11-29)
 *
 * Asterisk answers an incoming call with the codec list of the caller's offer, before it knows
 * which codec the called party will use (codec_prefs_outgoing_answer is not implemented in 24).
 * When both call legs then use different codecs, Asterisk transcodes, although both parties
 * may share a codec, e.g. a softphone with EVS/AMR-WB/G.722 calling a DECT phone with G.722.
 *
 * This module watches bridges: when a bridge holds exactly two PJSIP channels in state Up that
 * use different audio codecs, it picks the best codec (CODEC_ALIGN_ORDER, best first) that is
 * allowed on both endpoints, and re-INVITEs the leg(s) that use another codec to only that one
 * (PJSIP_MEDIA_OFFER + PJSIP_SEND_SESSION_REFRESH). Only legs whose endpoint sets
 * set_var=CODEC_ALIGN=yes are re-negotiated. If a re-INVITE fails (the device does not really
 * support the codec), the next candidate is tried (at most CODEC_ALIGN_TRIES rounds per bridge).
 *
 * Speech quality comes first: a transcoded call sounds like the worse of its two codecs, so only
 * codecs ranked at least as high as that one are candidates. EVS <-> G.722 may become G.722 (or
 * better), never G.711; if no such codec is reachable, the call keeps transcoding.
 *
 * Variables (channel or [globals]):
 *   CODEC_ALIGN=yes            on endpoints that may be re-INVITEd (pjsip.conf set_var)
 *   CODEC_ALIGN=any            same, and to every allowed codec, also one the device did not list in its
 *                              own SDP (trunks that accept codec re-INVITEs; an answerer lists only its pick)
 *   CODEC_ALIGN_ORDER=evs,opus,amrwb,g722,...   ranking, best first (default below)
 *   CODEC_ALIGN_HOOK=FUNC(args)   dialplan function written with "<own codec>,<other codec>" when the module is
 *                              done with the bridge (see legs_report), e.g. ODBC_CODEC_LIVE(${CALLID})
 *
 * Set by the module on incoming PJSIP calls (2026-12-01), for a permanent list of offered codecs:
 *   SDP_OFFER    audio codecs of the peer's initial INVITE offer, in its order, e.g.
 *                "EVS/16000,AMR-WB/16000,G722/8000,PCMA/8000,telephone-event/16000" (also codecs Asterisk
 *                does not know; static payload types without rtpmap by RFC 3551)
 *   SDP_REOFFER  the same for the last re-INVITE offer of the peer
 *
 * This program is free software, distributed under the terms of the GNU General Public License
 * Version 2 (it links against Asterisk).
 */

/*** MODULEINFO
	<depend>pjproject</depend>
	<depend>res_pjsip</depend>
	<depend>res_pjsip_session</depend>
	<support_level>extended</support_level>
 ***/

#include "asterisk.h"

#include "asterisk/astobj2.h"
#include "asterisk/bridge.h"
#include "asterisk/channel.h"
#include "asterisk/format.h"
#include "asterisk/format_cache.h"
#include "asterisk/logger.h"
#include "asterisk/module.h"
#include "asterisk/pbx.h"
#include <pjsip_ua.h>

#include "asterisk/res_pjsip.h"
#include "asterisk/res_pjsip_session.h"
#include "asterisk/rtp_engine.h"
#include "asterisk/stasis.h"
#include "asterisk/stasis_bridges.h"
#include "asterisk/stasis_message_router.h"
#include "asterisk/strings.h"
#include "asterisk/translate.h"
#include "asterisk/utils.h"

/* by speech quality: fullband/super-wideband, wideband (7 kHz), narrowband (3.4 kHz) */
#define DEFAULT_ORDER "evs,opus,g719,siren14,slin16,amrwb,g722,siren7,speex16,alaw,ulaw,amr,g726,ilbc,g729,gsm"
#define CODEC_ALIGN_TRIES 3
#define SETTLE_MS 8000 /* max. time for a re-INVITE to complete (mobile networks can take seconds) */
#define POLL_MS 250
#define RANK_NONE 1000 /* codec not in the ranking: worst */

static struct stasis_message_router *router;

struct leg {
	struct ast_channel *chan;
	char name[AST_CHANNEL_NAME];
	char codec[32];
	char allow[512];
	int eligible;
	int any_codec; /* CODEC_ALIGN=any: may be re-INVITEd to every allowed codec, not only those in its own SDP */
};

struct job {
	char bridge_id[AST_UUID_STR_LEN];
	char uid[2][AST_MAX_UNIQUEID];
};

static int in_list(const char *list, const char *codec)
{
	char buf[512], *tok, *rest;

	ast_copy_string(buf, list, sizeof(buf));
	rest = buf;
	while ((tok = strsep(&rest, "(|,)"))) {
		if (!strcasecmp(ast_strip(tok), codec)) {
			return 1;
		}
	}
	return 0;
}

/* position in the ranking (0 = best) */
static int rank_of(const char *order, const char *codec)
{
	char buf[512], *tok, *rest;
	int i = 0;

	ast_copy_string(buf, order, sizeof(buf));
	rest = buf;
	while ((tok = strsep(&rest, ","))) {
		tok = ast_strip(tok);
		if (ast_strlen_zero(tok)) {
			continue;
		}
		if (!strcasecmp(tok, codec)) {
			return i;
		}
		i++;
	}
	return RANK_NONE;
}

static int leg_get(struct leg *l, const char *uniqueid)
{
	char ep[80] = "", expr[128];
	const char *v;
	struct ast_format *f;

	memset(l, 0, sizeof(*l));
	if (!(l->chan = ast_channel_get_by_name(uniqueid))) {
		return -1;
	}
	ast_channel_lock(l->chan);
	if (strcmp(ast_channel_tech(l->chan)->type, "PJSIP") || ast_channel_state(l->chan) != AST_STATE_UP) {
		ast_channel_unlock(l->chan);
		return -1;
	}
	ast_copy_string(l->name, ast_channel_name(l->chan), sizeof(l->name));
	f = ast_channel_rawwriteformat(l->chan);
	ast_copy_string(l->codec, f ? ast_format_get_codec_name(f) : "", sizeof(l->codec));
	v = pbx_builtin_getvar_helper(l->chan, "CODEC_ALIGN");
	l->any_codec = v && !strcasecmp(v, "any");
	l->eligible = v && (ast_true(v) || l->any_codec);
	ast_channel_unlock(l->chan);

	if (ast_func_read(l->chan, "CHANNEL(endpoint)", ep, sizeof(ep)) || ast_strlen_zero(ep)) {
		return -1;
	}
	snprintf(expr, sizeof(expr), "PJSIP_ENDPOINT(%s,allow)", ep);
	if (ast_func_read(l->chan, expr, l->allow, sizeof(l->allow))) {
		return -1;
	}
	return 0;
}

/*
 * Did the phone list this codec in its SDP? res_pjsip_sdp_rtp copies every codec of the remote SDP into
 * the payload mappings of the RTP instance (not only the joint ones), so a send (tx) payload type exists
 * exactly for those. 1 = yes, 0 = no, and 1 if it cannot be determined (no RTP instance, unknown codec).
 */
static int peer_has(struct ast_channel *chan, const char *codec)
{
	struct ast_rtp_glue *glue = ast_rtp_instance_get_glue("PJSIP");
	struct ast_rtp_instance *rtp = NULL;
	struct ast_format *f = ast_format_cache_get(codec);
	int res = 1;

	if (glue && f) {
		glue->get_rtp_info(chan, &rtp);
		if (rtp) {
			res = ast_rtp_codecs_payload_code_tx(ast_rtp_instance_get_codecs(rtp), 1, f, 0) >= 0;
			ao2_ref(rtp, -1);
		}
	}
	ao2_cleanup(f);
	return res;
}

static void leg_put(struct leg *l)
{
	l->chan = ast_channel_unref(l->chan);
}

/* both channels still in the same bridge? */
static int still_bridged(struct leg *l, const char *bridge_id)
{
	struct ast_bridge *b;
	int res;

	ast_channel_lock(l->chan);
	b = ast_channel_get_bridge(l->chan);
	ast_channel_unlock(l->chan);
	res = b && !strcmp(b->uniqueid, bridge_id);
	ao2_cleanup(b);
	return res;
}

/* a translation path is in use: read/write format differs from the raw (wire) format, or a translator
 * is still attached although they are equal (left over by a re-negotiation, still applied by ast_read/ast_write) */
static int leg_translates(struct ast_channel *c)
{
	int res;

	ast_channel_lock(c);
	res = ast_format_cmp(ast_channel_readformat(c), ast_channel_rawreadformat(c)) == AST_FORMAT_CMP_NOT_EQUAL
		|| ast_format_cmp(ast_channel_writeformat(c), ast_channel_rawwriteformat(c)) == AST_FORMAT_CMP_NOT_EQUAL
		|| ast_channel_readtrans(c) || ast_channel_writetrans(c);
	ast_channel_unlock(c);
	return res;
}

/*
 * ast_set_read_format()/ast_set_write_format() return early when format and raw format already match and
 * keep such a stale translator: G.722 frames would still be turned into EVS. Free it under the channel lock
 * (ast_read/ast_write hold it too).
 */
static void leg_drop_stale_trans(struct ast_channel *c)
{
	ast_channel_lock(c);
	if (ast_channel_readtrans(c)
		&& ast_format_cmp(ast_channel_readformat(c), ast_channel_rawreadformat(c)) == AST_FORMAT_CMP_EQUAL) {
		ast_translator_free_path(ast_channel_readtrans(c));
		ast_channel_readtrans_set(c, NULL);
		ast_debug(1, "codec_align: %s: dropped stale read translator\n", ast_channel_name(c));
	}
	if (ast_channel_writetrans(c)
		&& ast_format_cmp(ast_channel_writeformat(c), ast_channel_rawwriteformat(c)) == AST_FORMAT_CMP_EQUAL) {
		ast_translator_free_path(ast_channel_writetrans(c));
		ast_channel_writetrans_set(c, NULL);
		ast_debug(1, "codec_align: %s: dropped stale write translator\n", ast_channel_name(c));
	}
	ast_channel_unlock(c);
}

/*
 * After a re-INVITE chan_pjsip/res_pjsip_sdp_rtp keep the channel's old read/write format and build a
 * path from the new wire codec to it, and the bridge never redoes its format setup (ASTERISK-22366): a
 * simple_bridge goes on transcoding G.722 -> EVS -> G.722. Those updates can arrive after we saw the new
 * codec (SDP answer and first RTP frame race), so for PATHS_MS we redo what bridge_simple does at start
 * (ast_channel_make_compatible) whenever a leg still translates, and let the bridge re-evaluate its
 * technology (native_rtp).
 */
#define PATHS_MS 3000
static void legs_fix_paths(struct leg *l)
{
	int t, fixes = 0;

	for (t = 0; t <= PATHS_MS; t += POLL_MS) {
		if (leg_translates(l[0].chan) || leg_translates(l[1].chan)) {
			if (ast_channel_make_compatible(l[0].chan, l[1].chan)) {
				ast_log(LOG_WARNING, "codec_align: %s <-> %s: could not reset the translation paths\n",
					l[0].name, l[1].name);
				return;
			}
			leg_drop_stale_trans(l[0].chan);
			leg_drop_stale_trans(l[1].chan);
			ast_channel_set_unbridged(l[0].chan, 1);
			ast_channel_set_unbridged(l[1].chan, 1);
			fixes++;
		}
		usleep(POLL_MS * 1000);
	}
	if (leg_translates(l[0].chan) || leg_translates(l[1].chan)) {
		ast_log(LOG_NOTICE, "codec_align: %s <-> %s: a translation path is still in use\n", l[0].name, l[1].name);
	} else {
		ast_debug(1, "codec_align: %s <-> %s: translation paths removed (%d resets)\n", l[0].name, l[1].name, fixes);
	}
}

/*
 * Comfort noise while transcoding (2026-11-30): a leg sending EVS/AMR-WB/AMR (or Opus) with DTX sends only a SID frame
 * every 160-240 ms during speech pauses. A translator produces output only for input, so the other (e.g.
 * G.722) leg got 20 ms of comfort noise followed by ~220 ms of nothing - the background "pumps". With a
 * jitter buffer on the DTX leg, every missing 20 ms slot becomes an interpolated (empty) frame, and the
 * EVS/AMR decoders (asterisk-evs/asterisk-amr) generate comfort noise from their CNG state for it. Only when
 * transcoding stays: the jitter buffer would prevent a native RTP bridge. CODEC_ALIGN_DTXFILL=no disables it.
 * The fixed jitter buffer: the adaptive one stops interpolating after 10 frames (max_contig_interp, hard-coded
 * in abstract_jb.c) and treats the rest of the pause as silence, but SIDs come only every 160-240 ms.
 * Constant delay = its size. 2026-12-01: 20 ms by default (was 60): measured with a real EVS DTX stream from a
 * mobile and 0-30 ms of added jitter, 20, 40 and 60 ms give the same continuity (a packet every 20 ms) and the
 * same speech quality, and 20 ms has 60 ms less delay. Trunk legs measured 0-0.1 ms jitter. CODEC_ALIGN_DTXFILL=<ms>
 * sets another size for a leg (e.g. 40 behind a jittery link).
 */
#define DTXFILL_JB_MS 20
static int dtx_codec(const char *codec)
{
	return !strcasecmp(codec, "evs") || !strcasecmp(codec, "amrwb") || !strcasecmp(codec, "amr")
		|| !strcasecmp(codec, "opus");
}

static void legs_dtx_fill(struct leg *l)
{
	int i;

	for (i = 0; i < 2; i++) {
		const char *v;
		int off, ms = DTXFILL_JB_MS;
		char size[16];

		if (!dtx_codec(l[i].codec) || !strcasecmp(l[i].codec, l[!i].codec)) {
			continue;
		}
		ast_channel_lock(l[i].chan);
		v = pbx_builtin_getvar_helper(l[i].chan, "CODEC_ALIGN_DTXFILL");
		off = v && ast_false(v);
		if (v && atoi(v) >= 20 && atoi(v) <= 500) {
			ms = atoi(v); /* CODEC_ALIGN_DTXFILL=<ms>: size of the fixed jitter buffer */
		}
		ast_channel_unlock(l[i].chan);
		if (off) {
			continue;
		}
		snprintf(size, sizeof(size), "%d", ms);
		if (ast_func_write(l[i].chan, "JITTERBUFFER(fixed)", size)) {
			ast_log(LOG_WARNING, "codec_align: %s: could not enable the jitter buffer for comfort noise\n", l[i].name);
		} else {
			ast_log(LOG_NOTICE, "codec_align: %s: jitter buffer on (fixed %s ms; %s DTX -> comfort noise while transcoding to %s)\n",
				l[i].name, size, l[i].codec, l[!i].codec);
		}
	}
}

/*
 * 2026-12-07: report the outcome. A leg whose channel variable CODEC_ALIGN_HOOK names a dialplan function (e.g.
 * set in a Dial U() subroutine: Set(CODEC_ALIGN_HOOK=ODBC_CODEC_LIVE(${CALLID}))) gets it written with
 * "<codec of this leg>,<codec of the other leg>" once the module is done with the bridge (aligned, already equal,
 * or transcoding stays), so a call list can show the codecs of a running call. The variable is expanded when it
 * is set; the function is written without a channel: func_odbc would otherwise put the bridged channel into
 * autoservice from this thread.
 */
static void legs_report(struct leg *l)
{
	int i;

	for (i = 0; i < 2; i++) {
		const char *v;
		char hook[256] = "", val[80];

		ast_channel_lock(l[i].chan);
		if ((v = pbx_builtin_getvar_helper(l[i].chan, "CODEC_ALIGN_HOOK"))) {
			ast_copy_string(hook, v, sizeof(hook));
		}
		ast_channel_unlock(l[i].chan);
		if (ast_strlen_zero(hook)) {
			continue;
		}
		snprintf(val, sizeof(val), "%s,%s", l[i].codec, l[!i].codec);
		if (ast_func_write(NULL, hook, val)) {
			ast_log(LOG_WARNING, "codec_align: %s: CODEC_ALIGN_HOOK %s failed\n", l[i].name, hook);
		} else {
			ast_debug(1, "codec_align: %s: %s=%s\n", l[i].name, hook, val);
		}
	}
}

static int invite_pending_task(void *data)
{
	struct ast_sip_session *session = data;

	/* no final response yet (after one, the transaction lingers in Completed for the ACK retransmissions) */
	return session->inv_session && session->inv_session->invite_tsx
		&& session->inv_session->invite_tsx->state < PJSIP_TSX_STATE_COMPLETED ? 1 : 0;
}

static int invite_confirmed_task(void *data)
{
	struct ast_sip_session *session = data;

	return session->inv_session && session->inv_session->state == PJSIP_INV_STATE_CONFIRMED ? 1 : 0;
}

/*
 * Wait (at most CONFIRM_MS) until the call is confirmed: on an incoming call we answered, the peer's ACK
 * for our 200 OK can take a while (o2: 1.6 s), and before it a re-INVITE is not allowed (RFC 3261 14.1) -
 * pjsip refused it, the request was lost and the round counted as rejected.
 */
#define CONFIRM_MS 5000
static int wait_confirmed(struct ast_channel *chan)
{
	struct ast_sip_channel_pvt *cp;
	struct ast_sip_session *session = NULL;
	int t, res = 0;

	ast_channel_lock(chan);
	if (!strcmp(ast_channel_tech(chan)->type, "PJSIP") && (cp = ast_channel_tech_pvt(chan)) && cp->session) {
		session = ao2_bump(cp->session);
	}
	ast_channel_unlock(chan);
	if (!session) {
		return 0;
	}
	for (t = 0; t < CONFIRM_MS; t += POLL_MS) {
		if ((res = ast_sip_push_task_wait_servant(session->serializer, invite_confirmed_task, session) > 0)) {
			break;
		}
		usleep(POLL_MS * 1000);
	}
	if (t) {
		ast_debug(1, "codec_align: %s confirmed after %d ms\n", ast_channel_name(chan), t);
	}
	ao2_ref(session, -1);
	return res;
}

/* is an INVITE transaction (our re-INVITE) of this PJSIP channel still running? Read in its serializer. */
static int invite_pending(struct ast_channel *chan)
{
	struct ast_sip_channel_pvt *cp;
	struct ast_sip_session *session = NULL;
	int res = 0;

	ast_channel_lock(chan);
	if (!strcmp(ast_channel_tech(chan)->type, "PJSIP") && (cp = ast_channel_tech_pvt(chan)) && cp->session) {
		session = ao2_bump(cp->session);
	}
	ast_channel_unlock(chan);
	if (session) {
		res = ast_sip_push_task_wait_servant(session->serializer, invite_pending_task, session) > 0;
		ao2_ref(session, -1);
	}
	return res;
}

/*
 * wait until both legs use the same codec, a leg is gone, the re-INVITE transactions are over (a
 * rejection, 488, then takes milliseconds, not SETTLE_MS: earlier the module only noticed success, so a
 * declining device cost 8 s per round, during which e.g. no DTX jitter buffer was set), or SETTLE_MS
 * passed. A local rejection can be over before the first poll: no transaction seen within 1 s = over.
 */
static void settle(struct job *job)
{
	int t, seen = 0, over = 0;

	for (t = 0; t < SETTLE_MS; t += POLL_MS) {
		struct ast_channel *c[2];
		char codec[2][32] = { "", "" };
		int i, gone = 0, pending = 0;

		usleep(POLL_MS * 1000);
		for (i = 0; i < 2; i++) {
			if (!(c[i] = ast_channel_get_by_name(job->uid[i]))) {
				gone = 1;
				continue;
			}
			ast_channel_lock(c[i]);
			if (ast_channel_rawwriteformat(c[i])) {
				ast_copy_string(codec[i], ast_format_get_codec_name(ast_channel_rawwriteformat(c[i])), sizeof(codec[i]));
			}
			ast_channel_unlock(c[i]);
			pending |= invite_pending(c[i]);
			ast_channel_unref(c[i]);
		}
		if (gone || !strcasecmp(codec[0], codec[1])) {
			return;
		}
		seen |= pending;
		if (over) {
			ast_debug(1, "codec_align: re-INVITE over after %d ms, codecs still differ\n", t + POLL_MS);
			return; /* one more poll after the transaction for the codec change to land */
		}
		over = !pending && (seen || t + POLL_MS >= 1000);
	}
}

static void *align_thread(void *data)
{
	struct job *job = data;
	char order[512], order_all[512], tried[512] = ",", last[40] = "";
	int round;

	for (round = 0; round <= CODEC_ALIGN_TRIES; round++) { /* the last round only checks the result */
		struct leg l[2];
		char *tok, *rest;
		const char *target = NULL;
		int i, ok = 1, qfloor, pos;

		if (round) {
			settle(job);
		} else {
			usleep(200 * 1000);
		}
		for (i = 0; i < 2; i++) {
			if (leg_get(&l[i], job->uid[i])) {
				ok = 0;
			}
		}
		if (ok && (!still_bridged(&l[0], job->bridge_id) || !still_bridged(&l[1], job->bridge_id))) {
			ok = 0;
		}
		if (!ok || !strcasecmp(l[0].codec, l[1].codec)) {
			if (ok && *last) {
				ast_log(LOG_NOTICE, "codec_align: %s and %s now both use %s (re-INVITE accepted)\n",
					l[0].name, l[1].name, l[0].codec);
				legs_fix_paths(l);
			} else if (ok) {
				ast_debug(1, "codec_align: %s and %s both use %s\n", l[0].name, l[1].name, l[0].codec);
			}
			if (ok) {
				legs_report(l);
			}
			for (i = 0; i < 2; i++) {
				if (l[i].chan) {
					leg_put(&l[i]);
				}
			}
			break;
		}

		if (*last) {
			ast_log(LOG_NOTICE, "codec_align: %s (%s) <-> %s (%s): re-INVITE to %s not accepted\n",
				l[0].name, l[0].codec, l[1].name, l[1].codec, last);
		}
		if (round == CODEC_ALIGN_TRIES) {
			ast_log(LOG_NOTICE, "codec_align: %s <-> %s: giving up after %d re-INVITE rounds, transcoding stays\n",
				l[0].name, l[1].name, CODEC_ALIGN_TRIES);
			legs_dtx_fill(l);
			legs_report(l);
			leg_put(&l[0]);
			leg_put(&l[1]);
			break;
		}
		{
			const char *o = pbx_builtin_getvar_helper(NULL, "CODEC_ALIGN_ORDER");

			ast_channel_lock(l[0].chan);
			if (!o) {
				o = pbx_builtin_getvar_helper(l[0].chan, "CODEC_ALIGN_ORDER");
			}
			ast_copy_string(order, o ? o : DEFAULT_ORDER, sizeof(order));
			ast_copy_string(order_all, order, sizeof(order_all));
			ast_channel_unlock(l[0].chan);
		}
		/* never below the current quality: the worse of the two codecs in use */
		qfloor = MAX(rank_of(order, l[0].codec), rank_of(order, l[1].codec));
		pos = 0;
		/* best codec allowed on both endpoints that every leg can reach (already uses it, or may be re-INVITEd) */
		rest = order;
		while ((tok = strsep(&rest, ","))) {
			char mark[40];

			tok = ast_strip(tok);
			snprintf(mark, sizeof(mark), ",%s,", tok);
			if (ast_strlen_zero(tok)) {
				continue;
			}
			if (pos++ > qfloor) {
				break; /* worse than what the call has now */
			}
			if (strstr(tried, mark)) {
				continue;
			}
			if (!in_list(l[0].allow, tok) || !in_list(l[1].allow, tok)) {
				continue;
			}
			if ((strcasecmp(l[0].codec, tok) && !l[0].eligible) || (strcasecmp(l[1].codec, tok) && !l[1].eligible)) {
				continue;
			}
			/*
			 * A leg is re-INVITEd only to a codec the phone put into its own SDP (offer or answer): KSipPhone
			 * set to Opus only answered a re-INVITE to G.722 with an SDP without codecs, and the call had no
			 * audio afterwards.
			 */
			/*
			 * 2026-12-01: CODEC_ALIGN=any (trunks that handle codec re-INVITEs, e.g. o2 and sipgate) skips this
			 * check: as the answerer of our offer, o2 lists only the codec it picked (EVS), although it accepts a
			 * re-INVITE to G.722 - so an outgoing call through it was never aligned.
			 */
			if ((strcasecmp(l[0].codec, tok) && !l[0].any_codec && !peer_has(l[0].chan, tok))
				|| (strcasecmp(l[1].codec, tok) && !l[1].any_codec && !peer_has(l[1].chan, tok))) {
				continue;
			}
			target = tok;
			break;
		}
		if (!target) {
			ast_log(LOG_NOTICE, "codec_align: %s (%s) <-> %s (%s): no common codec at least as good as %s reachable, transcoding stays\n",
				l[0].name, l[0].codec, l[1].name, l[1].codec,
				rank_of(order_all, l[0].codec) >= rank_of(order_all, l[1].codec) ? l[0].codec : l[1].codec);
			legs_dtx_fill(l);
			legs_report(l);
			leg_put(&l[0]);
			leg_put(&l[1]);
			break;
		}
		snprintf(tried + strlen(tried), sizeof(tried) - strlen(tried), "%s,", target);
		ast_copy_string(last, target, sizeof(last));
		for (i = 0; i < 2; i++) {
			if (strcasecmp(l[i].codec, target)) {
				ast_log(LOG_NOTICE, "codec_align: %s uses %s, %s uses %s -> re-INVITE %s to %s\n",
					l[i].name, l[i].codec, l[!i].name, l[!i].codec, l[i].name, target);
				if (!wait_confirmed(l[i].chan)) {
					ast_log(LOG_NOTICE, "codec_align: %s: call not confirmed (no ACK) within %d ms, no re-INVITE\n",
						l[i].name, CONFIRM_MS);
					continue;
				}
				ast_func_write(l[i].chan, "PJSIP_MEDIA_OFFER(audio)", target);
				ast_func_write(l[i].chan, "PJSIP_SEND_SESSION_REFRESH()", "invite");
			}
		}
		leg_put(&l[0]);
		leg_put(&l[1]);
	}
	ast_free(job);
	return NULL;
}

static void bridge_enter_cb(void *data, struct stasis_subscription *sub, struct stasis_message *message)
{
	struct ast_bridge_blob *blob = stasis_message_data(message);
	struct ao2_iterator it;
	char *uid;
	struct job *job;
	pthread_t th;
	int n = 0;

	if (!blob || !blob->bridge || blob->bridge->num_channels != 2 || !blob->bridge->channels) {
		return;
	}
	if (!(job = ast_calloc(1, sizeof(*job)))) {
		return;
	}
	ast_copy_string(job->bridge_id, blob->bridge->uniqueid, sizeof(job->bridge_id));
	it = ao2_iterator_init(blob->bridge->channels, 0);
	while ((uid = ao2_iterator_next(&it))) {
		if (n < 2) {
			ast_copy_string(job->uid[n], uid, sizeof(job->uid[n]));
		}
		n++;
		ao2_ref(uid, -1);
	}
	ao2_iterator_destroy(&it);
	if (n != 2 || ast_pthread_create_detached(&th, NULL, align_thread, job)) {
		ast_free(job);
	}
}

/*
 * 2026-11-30: call quality sampler. Every QOS_SAMPLE_MS, the RTCP statistics of every PJSIP channel (lost packets
 * ours/reported by the peer, jitter, RTT, media experience score) go into its channel variable QOS_RTCP. A hangup
 * handler (log-qos in the dialplan) writes the last sample into the call list: read at hangup, the media session
 * is often gone already (the peer's BYE), while channel variables live until the channel is destroyed.
 */
#define QOS_SAMPLE_MS 2000

static pthread_t qos_thread_id = AST_PTHREADT_NULL;
AST_MUTEX_DEFINE_STATIC(qos_lock);
static ast_cond_t qos_cond;
static int qos_stop;

static void qos_sample(struct ast_channel *chan)
{
	struct ast_rtp_glue *glue;
	struct ast_rtp_instance *rtp = NULL;
	char buf[512];

	ast_channel_lock(chan);
	if (!strcmp(ast_channel_tech(chan)->type, "PJSIP") && ast_channel_state(chan) == AST_STATE_UP
		&& (glue = ast_rtp_instance_get_glue("PJSIP"))) {
		glue->get_rtp_info(chan, &rtp);
		if (rtp && ast_rtp_instance_get_quality(rtp, AST_RTP_INSTANCE_STAT_FIELD_QUALITY, buf, sizeof(buf))) {
			pbx_builtin_setvar_helper(chan, "QOS_RTCP", buf);
		}
	}
	ast_channel_unlock(chan);
	ao2_cleanup(rtp);
}

static void *qos_thread(void *data)
{
	ast_mutex_lock(&qos_lock);
	while (!qos_stop) {
		struct timeval tv = ast_tvadd(ast_tvnow(), ast_samp2tv(QOS_SAMPLE_MS, 1000));
		struct timespec ts = { .tv_sec = tv.tv_sec, .tv_nsec = tv.tv_usec * 1000 };
		struct ast_channel_iterator *it;
		struct ast_channel *chan;

		ast_cond_timedwait(&qos_cond, &qos_lock, &ts);
		if (qos_stop) {
			break;
		}
		ast_mutex_unlock(&qos_lock);
		if ((it = ast_channel_iterator_all_new())) {
			while ((chan = ast_channel_iterator_next(it))) {
				qos_sample(chan);
				ast_channel_unref(chan);
			}
			ast_channel_iterator_destroy(it);
		}
		ast_mutex_lock(&qos_lock);
	}
	ast_mutex_unlock(&qos_lock);
	return NULL;
}

/*
 * 2026-12-01: the codecs a peer offers. The dialplan cannot read the SDP of an INVITE (CHANNEL() only knows
 * the negotiated formats, without the codecs we do not allow), so this supplement puts the audio codecs of
 * each offer the peer sends - names as in its SDP, in its order, also unknown ones - into SDP_OFFER (initial
 * INVITE) or SDP_REOFFER (re-INVITE). It runs after chan_pjsip created the channel.
 */
static const char *static_pt_name(int pt)
{
	/* RFC 3551 static audio payload types */
	switch (pt) {
	case 0: return "PCMU/8000";
	case 3: return "GSM/8000";
	case 4: return "G723/8000";
	case 5: return "DVI4/8000";
	case 6: return "DVI4/16000";
	case 7: return "LPC/8000";
	case 8: return "PCMA/8000";
	case 9: return "G722/8000";
	case 10: return "L16/44100/2";
	case 11: return "L16/44100";
	case 12: return "QCELP/8000";
	case 13: return "CN/8000";
	case 15: return "G728/8000";
	case 16: return "DVI4/11025";
	case 17: return "DVI4/22050";
	case 18: return "G729/8000";
	default: return NULL;
	}
}

static void sdp_audio_codecs(const pjmedia_sdp_session *sdp, struct ast_str **out)
{
	unsigned int m, f, a;

	for (m = 0; m < sdp->media_count; m++) {
		const pjmedia_sdp_media *media = sdp->media[m];

		if (pj_strcmp2(&media->desc.media, "audio") || !media->desc.port) {
			continue; /* not audio, or a declined stream */
		}
		for (f = 0; f < media->desc.fmt_count; f++) {
			char name[64] = "";
			const int pt = pj_strtoul(&media->desc.fmt[f]);

			for (a = 0; a < media->attr_count; a++) {
				pjmedia_sdp_rtpmap rtpmap;

				if (pj_strcmp2(&media->attr[a]->name, "rtpmap")
					|| pjmedia_sdp_attr_get_rtpmap(media->attr[a], &rtpmap) != PJ_SUCCESS
					|| pj_strcmp(&rtpmap.pt, &media->desc.fmt[f])) {
					continue;
				}
				snprintf(name, sizeof(name), "%.*s/%u%s%.*s", (int) pj_strlen(&rtpmap.enc_name),
					pj_strbuf(&rtpmap.enc_name), rtpmap.clock_rate, rtpmap.param.slen ? "/" : "",
					(int) pj_strlen(&rtpmap.param), pj_strbuf(&rtpmap.param));
				break;
			}
			if (!*name) {
				const char *s = static_pt_name(pt);

				snprintf(name, sizeof(name), "%s", s ? s : "");
				if (!*name) {
					snprintf(name, sizeof(name), "pt%d", pt); /* dynamic type without rtpmap */
				}
			}
			ast_str_append(out, 0, "%s%s", ast_str_strlen(*out) ? "," : "", name);
		}
	}
}

static int offer_incoming_request(struct ast_sip_session *session, struct pjsip_rx_data *rdata)
{
	pjsip_rdata_sdp_info *info;
	struct ast_str *codecs;

	if (!session->channel || rdata->msg_info.msg->line.req.method.id != PJSIP_INVITE_METHOD) {
		return 0;
	}
	info = pjsip_rdata_get_sdp_info(rdata);
	if (!info || !info->sdp || info->sdp_err != PJ_SUCCESS) {
		return 0; /* no offer in this INVITE (late offer) */
	}
	if (!(codecs = ast_str_create(256))) {
		return 0;
	}
	sdp_audio_codecs(info->sdp, &codecs);
	if (ast_str_strlen(codecs)) {
		/* an initial INVITE has no To tag; a re-INVITE within the dialog has one */
		const int reinvite = rdata->msg_info.to && rdata->msg_info.to->tag.slen;

		pbx_builtin_setvar_helper(session->channel, reinvite ? "SDP_REOFFER" : "SDP_OFFER", ast_str_buffer(codecs));
	}
	ast_free(codecs);
	return 0;
}

static struct ast_sip_session_supplement offer_supplement = {
	.method = "INVITE",
	.priority = AST_SIP_SUPPLEMENT_PRIORITY_CHANNEL + 1,
	.incoming_request = offer_incoming_request,
};

static int unload_module(void)
{
	ast_sip_session_unregister_supplement(&offer_supplement);
	if (qos_thread_id != AST_PTHREADT_NULL) {
		ast_mutex_lock(&qos_lock);
		qos_stop = 1;
		ast_cond_signal(&qos_cond);
		ast_mutex_unlock(&qos_lock);
		pthread_join(qos_thread_id, NULL);
		qos_thread_id = AST_PTHREADT_NULL;
		ast_cond_destroy(&qos_cond);
	}
	stasis_message_router_unsubscribe_and_join(router);
	router = NULL;
	return 0;
}

static int load_module(void)
{
	router = stasis_message_router_create(ast_bridge_topic_all());
	if (!router) {
		return AST_MODULE_LOAD_DECLINE;
	}
	if (stasis_message_router_add(router, ast_channel_entered_bridge_type(), bridge_enter_cb, NULL)) {
		unload_module();
		return AST_MODULE_LOAD_DECLINE;
	}
	ast_sip_session_register_supplement(&offer_supplement);
	qos_stop = 0;
	ast_cond_init(&qos_cond, NULL);
	if (ast_pthread_create_background(&qos_thread_id, NULL, qos_thread, NULL)) {
		ast_log(LOG_WARNING, "codec_align: no thread for the call quality samples (QOS_RTCP)\n");
		qos_thread_id = AST_PTHREADT_NULL;
		ast_cond_destroy(&qos_cond);
	}
	return AST_MODULE_LOAD_SUCCESS;
}

AST_MODULE_INFO(ASTERISK_GPL_KEY, AST_MODFLAG_DEFAULT, "Codec alignment in two-party bridges (re-INVITE to avoid transcoding)",
	.support_level = AST_MODULE_SUPPORT_EXTENDED,
	.load = load_module,
	.unload = unload_module,
	.requires = "res_pjsip,res_pjsip_session",
);
