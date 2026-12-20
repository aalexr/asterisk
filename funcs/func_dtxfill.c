/*
 * Asterisk -- An open source telephony toolkit.
 *
 * This program is free software, distributed under the terms of
 * the GNU General Public License Version 2. See the LICENSE file
 * at the top of the source tree.
 */

/*! \file
 *
 * \brief Continuous comfort noise while an EVS peer is in DTX
 *
 * While the far end is silent, EVS DTX sends one SID frame about every 160 ms
 * and nothing in between. Transcoded packet by packet, a G.722/PCM/Opus client
 * then gets 20 ms of comfort noise and 140 ms of nothing, over and over, which
 * some phones play as a ticking noise.
 *
 * Set(DTXFILL()=on) on the EVS channel adds a read framehook with a timer. After
 * a SID it produces an empty voice frame for every 20 ms that passes without a
 * packet; codec_vevs decodes those as continued comfort noise (native PLC).
 *
 * This is not a jitter buffer: frames from the network are returned untouched
 * and at once, never queued, reordered or dropped. Gaps during speech (packet
 * loss) are left alone too.
 *
 * \ingroup functions
 */

/*** MODULEINFO
	<support_level>extended</support_level>
 ***/

#include "asterisk.h"

#include "asterisk/module.h"
#include "asterisk/channel.h"
#include "asterisk/datastore.h"
#include "asterisk/format.h"
#include "asterisk/format_cache.h"
#include "asterisk/framehook.h"
#include "asterisk/pbx.h"
#include "asterisk/strings.h"
#include "asterisk/timing.h"
#include "asterisk/utils.h"
#include "asterisk/vevs.h"

/*** DOCUMENTATION
	<function name="DTXFILL" language="en_US">
		<synopsis>
			Fill the DTX pauses of an EVS channel with comfort noise.
		</synopsis>
		<syntax />
		<description>
			<para>Set to a true value to send the bridged peer continuous comfort
			noise while this channel's far end is in DTX, to a false value to stop.
			Only EVS audio read from the channel is affected; received frames are
			neither delayed nor changed.</para>
		</description>
	</function>
 ***/

#define FRAME_MS 20
#define FRAME_SAMPLES 320	/* EVS frames count 16 kHz samples (codec_builtin.c) */
/* How long after its nominal time a missing frame is made up. SIDs arrive with
 * some jitter (+-12 ms seen on O2 DE), and with the 5 ms timer steps this makes
 * it 15 ms: the last filler goes out 5 ms before the next SID is due, and one
 * for the SID itself only when that is 15 ms late. */
#define FILL_LAG_MS 12
#define TIMER_RATE 200		/* 5 ms steps, and only while in DTX */
/* Stop when the far end goes quiet altogether (6 missing SIDs) */
#define MAX_FILL_FRAMES 50

struct dtxfill {
	struct ast_timer *timer;
	struct ast_format *format;
	struct timeval arrival;		/* when the last SID came in */
	struct timeval delivery;	/* its delivery time, if it had one */
	long ts;			/* its timestamp in ms, if has_ts */
	int has_ts;
	int stream_num;
	int filled;			/* frames made up since then */
	int active;			/* in DTX: the timer is running */
	unsigned int total;		/* statistics for the debug log */
	unsigned int late;
};

static void dtxfill_free(struct dtxfill *d)
{
	if (d->timer) {
		ast_timer_close(d->timer);
	}
	ao2_cleanup(d->format);
	ast_free(d);
}

static void hook_destroy_cb(void *data)
{
	struct dtxfill *d = data;

	ast_debug(1, "DTXFILL: %u comfort noise frames added, %u frames came later than their filler\n",
		d->total, d->late);
	dtxfill_free(d);
}

static void dtx_stop(struct dtxfill *d)
{
	if (d->active) {
		d->active = 0;
		ast_timer_set_rate(d->timer, 0);
	}
}

/*! Is this payload a single EVS Primary SID (TS 26.445 A.2)? */
static int is_evs_sid(const struct ast_frame *f)
{
	const unsigned char *p = f->data.ptr;
	const struct evs_attr *attr = ast_format_get_attribute_data(f->subclass.format);
	int hf_only = attr && attr->ftmp_hf_only.set == 1 && attr->ftmp_hf_only.val == 1;

	switch (f->datalen) {
	case 6: /* compact: 48 bits are the SID */
		return !hf_only;
	case 7: /* header-full ToC + SID; in compact mode 56 bits are a speech frame */
		return hf_only && p[0] == 0x0c;
	case 8: /* header-full CMR + ToC + SID */
		return (p[0] & 0x80) && p[1] == 0x0c;
	default:
		return 0;
	}
}

static void voice_received(struct dtxfill *d, struct ast_frame *f)
{
	int has_ts = ast_test_flag(f, AST_FRFLAG_HAS_TIMING_INFO) ? 1 : 0;

	if (d->active && has_ts && d->has_ts && d->filled
		&& f->ts > d->ts && f->ts <= d->ts + (long) d->filled * FRAME_MS) {
		d->late++;
	}

	if (ast_format_cmp(f->subclass.format, ast_format_vevs) == AST_FORMAT_CMP_NOT_EQUAL || !is_evs_sid(f)) {
		dtx_stop(d);
		return;
	}

	ao2_replace(d->format, f->subclass.format);
	d->arrival = ast_tvnow();
	d->delivery = f->delivery;
	d->ts = f->ts;
	d->has_ts = has_ts;
	d->stream_num = f->stream_num;
	d->filled = 0;
	if (!d->active && !ast_timer_set_rate(d->timer, TIMER_RATE)) {
		d->active = 1;
	}
}

/*! The frame that is due now, or NULL */
static struct ast_frame *fill_frame(struct dtxfill *d)
{
	struct ast_frame tmp = { 0, };
	int64_t elapsed;
	int offset;

	if (!d->active) {
		return NULL;
	}
	elapsed = ast_tvdiff_ms(ast_tvnow(), d->arrival);
	offset = (d->filled + 1) * FRAME_MS;
	if (elapsed < 0 || d->filled >= MAX_FILL_FRAMES) {
		dtx_stop(d); /* the clock was set back, or the far end stopped sending */
		return NULL;
	}
	if (elapsed < offset + FILL_LAG_MS) {
		return NULL;
	}

	tmp.frametype = AST_FRAME_VOICE;
	tmp.subclass.format = d->format;
	tmp.samples = FRAME_SAMPLES;
	tmp.len = FRAME_MS;
	tmp.offset = AST_FRIENDLY_OFFSET;
	tmp.stream_num = d->stream_num;
	tmp.src = "func_dtxfill";
	if (!ast_tvzero(d->delivery)) {
		tmp.delivery = ast_tvadd(d->delivery, ast_tv(offset / 1000, (offset % 1000) * 1000));
	}
	if (d->has_ts) {
		ast_set_flag(&tmp, AST_FRFLAG_HAS_TIMING_INFO);
		tmp.ts = d->ts + offset;
	}
	d->filled++;
	d->total++;

	return ast_frdup(&tmp);
}

static struct ast_frame *hook_event_cb(struct ast_channel *chan, struct ast_frame *frame,
	enum ast_framehook_event event, void *data)
{
	struct dtxfill *d = data;
	struct ast_frame *fill;

	if (event != AST_FRAMEHOOK_EVENT_READ) {
		return frame;
	}

	if (ast_channel_fdno(chan) == AST_JITTERBUFFER_FD && d->active && ast_timer_ack(d->timer, 1) < 0) {
		ast_log(LOG_ERROR, "Failed to acknowledge the DTXFILL timer\n");
		dtx_stop(d);
		return frame;
	}

	if (!frame) {
		return frame;
	}

	switch (frame->frametype) {
	case AST_FRAME_VOICE:
		/* A requeued frame went through here before */
		if (frame->datalen && !ast_test_flag(frame, AST_FRFLAG_REQUEUED)) {
			voice_received(d, frame);
		}
		break;
	case AST_FRAME_CONTROL:
		switch (frame->subclass.integer) {
		case AST_CONTROL_HOLD:
		case AST_CONTROL_UNHOLD:
		case AST_CONTROL_SRCUPDATE:
		case AST_CONTROL_SRCCHANGE:
			dtx_stop(d); /* new timestamps may follow */
			break;
		default:
			break;
		}
		break;
	case AST_FRAME_NULL:
		if ((fill = fill_frame(d))) {
			ast_frfree(frame);
			return fill;
		}
		break;
	default:
		break;
	}

	return frame;
}

static int hook_consume_cb(void *data, enum ast_frame_type type)
{
	return type == AST_FRAME_VOICE || type == AST_FRAME_CONTROL;
}

static void datastore_destroy_cb(void *data)
{
	ast_free(data);
}

static const struct ast_datastore_info dtxfill_datastore = {
	.type = "dtxfill",
	.destroy = datastore_destroy_cb,
};

/*! Call with the channel locked */
static void dtxfill_remove(struct ast_channel *chan)
{
	struct ast_datastore *datastore = ast_channel_datastore_find(chan, &dtxfill_datastore, NULL);

	if (datastore) {
		ast_channel_set_fd(chan, AST_JITTERBUFFER_FD, -1);
		ast_framehook_detach(chan, *(int *) datastore->data);
		ast_channel_datastore_remove(chan, datastore);
		ast_datastore_free(datastore);
	}
}

static int dtxfill_write(struct ast_channel *chan, const char *cmd, char *data, const char *value)
{
	struct ast_framehook_interface interface = {
		.version = AST_FRAMEHOOK_INTERFACE_VERSION,
		.event_cb = hook_event_cb,
		.destroy_cb = hook_destroy_cb,
		.consume_cb = hook_consume_cb,
	};
	struct ast_datastore *datastore;
	struct dtxfill *d;
	int *id;

	if (!chan) {
		ast_log(LOG_WARNING, "No channel was provided to %s function.\n", cmd);
		return -1;
	}

	if (!ast_true(value)) {
		ast_channel_lock(chan);
		dtxfill_remove(chan);
		ast_channel_unlock(chan);
		return 0;
	}

	if (!(d = ast_calloc(1, sizeof(*d)))) {
		return -1;
	}
	if (!(d->timer = ast_timer_open())) {
		ast_log(LOG_WARNING, "%s: no timer available\n", cmd);
		dtxfill_free(d);
		return -1;
	}

	ast_channel_lock(chan);
	dtxfill_remove(chan);
	if (ast_channel_fd_isset(chan, AST_JITTERBUFFER_FD)) {
		ast_channel_unlock(chan);
		ast_log(LOG_WARNING, "%s: %s has a jitter buffer, not filling DTX pauses\n", cmd, ast_channel_name(chan));
		dtxfill_free(d);
		return -1;
	}

	datastore = ast_datastore_alloc(&dtxfill_datastore, NULL);
	id = ast_calloc(1, sizeof(*id));
	if (!datastore || !id) {
		ast_channel_unlock(chan);
		if (datastore) {
			ast_datastore_free(datastore);
		}
		ast_free(id);
		dtxfill_free(d);
		return -1;
	}
	datastore->data = id;

	interface.data = d;
	if ((*id = ast_framehook_attach(chan, &interface)) < 0) {
		ast_channel_unlock(chan);
		ast_datastore_free(datastore);
		dtxfill_free(d);
		return -1;
	}
	ast_channel_datastore_add(chan, datastore);
	ast_channel_set_fd(chan, AST_JITTERBUFFER_FD, ast_timer_fd(d->timer));
	ast_channel_unlock(chan);

	return 0;
}

static struct ast_custom_function dtxfill_function = {
	.name = "DTXFILL",
	.write = dtxfill_write,
};

static int unload_module(void)
{
	return ast_custom_function_unregister(&dtxfill_function);
}

static int load_module(void)
{
	return ast_custom_function_register(&dtxfill_function) ? AST_MODULE_LOAD_DECLINE : AST_MODULE_LOAD_SUCCESS;
}

AST_MODULE_INFO_STANDARD_EXTENDED(ASTERISK_GPL_KEY, "Comfort noise for EVS DTX pauses");
