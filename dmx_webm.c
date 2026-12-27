/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / WebM demultiplexer filter
 *  based on nestegg (https://github.com/mozilla/nestegg)
 *
 *  Follows the same "full file only" pattern as avidmx: nestegg needs
 *  seekable access (SeekHead/Cues) that a single forward pass over a
 *  GF_FilterPid cannot provide, so this filter asks the source for the
 *  full local file and opens it directly via gf_fopen/gf_fseek/gf_fread,
 *  wrapped as a nestegg_io.
 *
 *  One output PID is declared per exposed track: the first video track, in
 *  AV1, VP8, VP9, H.264 or HEVC, plus every audio track in Vorbis, Opus, AAC,
 *  FLAC, MP3, AC-3, E-AC-3, Dolby TrueHD or MLP - the codecs that a filter of
 *  the player decodes from packets. Tracks in any other codec are skipped, as
 *  are those whose packets are compressed; the bytes that some tools take off
 *  the start of every packet are put back.
 *
 *  Matroska gives the time a picture is shown at, not the time it is decoded
 *  at: for H.264 and HEVC the latter is worked out from the order of the
 *  former (see video_packet).
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <gpac/bitstream.h>
#include <string.h>

#include <nestegg/nestegg.h>

/* pictures that may be decoded ahead of the one shown: 16 in both codecs */
#define REORDER 17

/* the times of the packets are given in microseconds */
#define TIMESCALE 1000000

typedef struct
{
	GF_FilterPid *opid;
	/* what is missing at the start of every packet */
	const u8 *head;
	u32 head_size;
	/* duration of a packet, 0 if the file does not say */
	u64 duration;

	/* raw sound: the bytes of a sample of all channels, and the samples sent */
	u32 frame_size, rate;
	u32 swap; /* the bytes of a sample to put in the other order */
	u64 samples;

	/* H.264 and HEVC: the packets whose decoding time is not known yet, and the
	 * presentation times that were not given as decoding times yet, sorted */
	Bool reorder;
	GF_FilterPacket *wait[REORDER];
	u64 cts[REORDER], times[REORDER];
	u32 nb_wait;
	u64 shift, last_dts;
	Bool started;
} Track;

typedef struct
{
	GF_FilterPid *ipid;

	const char *src_url;
	FILE *fp;

	Bool is_playing;

	nestegg *demux;
	/* indexed by nestegg track number, opid being NULL for tracks we skip.
	 * Packets are routed with this table. */
	Track *tracks;
	u32 nb_tracks;
	Bool has_video_track, has_track;
} GF_WebMDmxCtx;

static int64_t webm_io_read(void *buffer, size_t length, void *userdata)
{
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)userdata;
	size_t nb_read = gf_fread(buffer, length, ctx->fp);
	if (!nb_read && length) return gf_feof(ctx->fp) ? 0 : -1;
	return (int64_t)nb_read;
}

static int webm_io_seek(int64_t offset, int whence, void *userdata)
{
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)userdata;
	return gf_fseek(ctx->fp, offset, whence);
}

static int64_t webm_io_tell(void *userdata)
{
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)userdata;
	return (int64_t)gf_ftell(ctx->fp);
}

static void drop_waiting(Track *tk)
{
	while (tk->nb_wait)
		gf_filter_pck_discard(tk->wait[--tk->nb_wait]);
}

static GF_Err webmdmx_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	const GF_PropertyValue *p;
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		ctx->ipid = NULL;
		if (ctx->tracks)
		{
			u32 i;
			for (i = 0; i < ctx->nb_tracks; i++)
			{
				drop_waiting(&ctx->tracks[i]);
				if (ctx->tracks[i].opid) gf_filter_pid_remove(ctx->tracks[i].opid);
			}
			gf_free(ctx->tracks);
			ctx->tracks = NULL;
			ctx->nb_tracks = 0;
		}
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	if (!ctx->ipid)
	{
		GF_FilterEvent fevt;
		ctx->ipid = pid;

		/* we work with full file only, ask the source for it */
		GF_FEVT_INIT(fevt, GF_FEVT_PLAY_HINT, pid);
		fevt.play.start_range = 0;
		fevt.base.on_pid = ctx->ipid;
		fevt.play.full_file_only = GF_TRUE;
		gf_filter_pid_send_event(ctx->ipid, &fevt);
	}

	/* nestegg reads a file, whose path is only known once an HTTP source has been
	 * downloaded, in answer to the PLAY_HINT above. Refusing the connection here
	 * would blacklist the filter before that: the path is read again when the file
	 * is opened, at the end of the input (webmdmx_process). */
	p = gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_FILEPATH);
	if (p) ctx->src_url = p->value.string;

	return GF_OK;
}

static Bool webmdmx_process_event(GF_Filter *filter, const GF_FilterEvent *evt)
{
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)gf_filter_get_udta(filter);
	switch (evt->base.type)
	{
	case GF_FEVT_PLAY:
		ctx->is_playing = GF_TRUE;
		/* cancel play event, we work with full file */
		return GF_TRUE;
	case GF_FEVT_STOP:
		ctx->is_playing = GF_FALSE;
		return GF_FALSE;
	default:
		return GF_FALSE;
	}
}

/* The format of raw sound in GPAC, 0 if there is none for it. */
static u32 pcm_format(int nestegg_codec, u32 depth)
{
	if (nestegg_codec == NESTEGG_CODEC_PCM_FLOAT)
		return (depth == 32) ? GF_AUDIO_FMT_FLT : (depth == 64) ? GF_AUDIO_FMT_DBL : 0;
	/* 8 bits have no order, and no sign. The highest byte first is turned round
	 * here: GPAC converts 24 bits of that order with 8 bits of precision. */
	switch (depth)
	{
	case 8: return GF_AUDIO_FMT_U8;
	case 16: return GF_AUDIO_FMT_S16;
	case 24: return GF_AUDIO_FMT_S24;
	case 32: return GF_AUDIO_FMT_S32;
	default: return 0;
	}
}

static GF_Err webmdmx_open(GF_Filter *filter, GF_WebMDmxCtx *ctx)
{
	nestegg_io io;
	unsigned int i, track_count;

	if (!ctx->src_url) return GF_NOT_SUPPORTED;

	ctx->fp = gf_fopen(ctx->src_url, "rb");
	if (!ctx->fp)
	{
		gf_filter_setup_failure(filter, GF_URL_ERROR);
		return GF_NOT_SUPPORTED;
	}

	io.read = webm_io_read;
	io.seek = webm_io_seek;
	io.tell = webm_io_tell;
	io.userdata = ctx;

	if (nestegg_init(&ctx->demux, io, NULL, -1) != 0)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[WebMDmx] Failed to parse WebM/Matroska container\n"));
		return GF_NON_COMPLIANT_BITSTREAM;
	}

	if (nestegg_track_count(ctx->demux, &track_count) != 0)
		return GF_NON_COMPLIANT_BITSTREAM;

	ctx->nb_tracks = track_count;
	ctx->tracks = gf_malloc(sizeof(Track) * (track_count ? track_count : 1));
	if (!ctx->tracks) return GF_OUT_OF_MEM;
	memset(ctx->tracks, 0, sizeof(Track) * (track_count ? track_count : 1));

	for (i = 0; i < track_count; i++)
	{
		int track_type = nestegg_track_type(ctx->demux, i);
		int nestegg_codec = nestegg_track_codec_id(ctx->demux, i);
		u32 gpac_codec;
		GF_FilterPid *opid;
		unsigned char *head;
		size_t head_size;
		uint64_t duration = 0;

		if (nestegg_track_stripped_header(ctx->demux, i, &head, &head_size) != 0)
		{
			GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[WebMDmx] Track %d is compressed or encrypted, skipped\n", i + 1));
			continue;
		}

		if (track_type == NESTEGG_TRACK_VIDEO)
		{
			nestegg_video_params vparams;

			//only the first video track is exposed
			if (ctx->has_video_track) continue;

			switch (nestegg_codec)
			{
			case NESTEGG_CODEC_AV1: gpac_codec = GF_CODECID_AV1; break;
			case NESTEGG_CODEC_VP8: gpac_codec = GF_CODECID_VP8; break;
			case NESTEGG_CODEC_VP9: gpac_codec = GF_CODECID_VP9; break;
			case NESTEGG_CODEC_AVC: gpac_codec = GF_CODECID_AVC; break;
			case NESTEGG_CODEC_HEVC: gpac_codec = GF_CODECID_HEVC; break;
			case NESTEGG_CODEC_FFV1: gpac_codec = GF_CODECID_FFV1; break;
			default: continue;
			}

			opid = gf_filter_pid_new(filter);
			if (!opid) continue;
			gf_filter_pid_set_property(opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
			gf_filter_pid_set_property(opid, GF_PROP_PID_CODECID, &PROP_UINT(gpac_codec));
			gf_filter_pid_set_property(opid, GF_PROP_PID_UNFRAMED, &PROP_BOOL(GF_FALSE));
			gf_filter_pid_set_property(opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(TIMESCALE));

			memset(&vparams, 0, sizeof(vparams));
			if (nestegg_track_video_params(ctx->demux, i, &vparams) == 0)
			{
				gf_filter_pid_set_property(opid, GF_PROP_PID_WIDTH, &PROP_UINT(vparams.width));
				gf_filter_pid_set_property(opid, GF_PROP_PID_HEIGHT, &PROP_UINT(vparams.height));
			}
			if ((nestegg_track_default_duration(ctx->demux, i, &duration) == 0) && (duration > 1000000) && (duration < 4000000000ULL))
				gf_filter_pid_set_property(opid, GF_PROP_PID_FPS, &PROP_FRAC_INT(1000000000, (u32)duration));
			ctx->has_video_track = GF_TRUE;
		}
		else if (track_type == NESTEGG_TRACK_AUDIO)
		{
			nestegg_audio_params aparams;
			u32 pcm = 0;

			memset(&aparams, 0, sizeof(aparams));
			if (nestegg_track_audio_params(ctx->demux, i, &aparams) != 0)
				memset(&aparams, 0, sizeof(aparams));

			switch (nestegg_codec)
			{
			case NESTEGG_CODEC_VORBIS: gpac_codec = GF_CODECID_VORBIS; break;
			case NESTEGG_CODEC_OPUS: gpac_codec = GF_CODECID_OPUS; break;
			case NESTEGG_CODEC_AAC: gpac_codec = GF_CODECID_AAC_MPEG4; break;
			case NESTEGG_CODEC_FLAC: gpac_codec = GF_CODECID_FLAC; break;
			case NESTEGG_CODEC_MP3: gpac_codec = GF_CODECID_MPEG_AUDIO; break;
			case NESTEGG_CODEC_AC3: gpac_codec = GF_CODECID_AC3; break;
			case NESTEGG_CODEC_EAC3: gpac_codec = GF_CODECID_EAC3; break;
			case NESTEGG_CODEC_TRUEHD: gpac_codec = GF_CODECID_TRUEHD; break;
			case NESTEGG_CODEC_PCM:
			case NESTEGG_CODEC_PCM_BE:
			case NESTEGG_CODEC_PCM_FLOAT:
				pcm = pcm_format(nestegg_codec, aparams.depth);
				if (!pcm || !aparams.channels || (aparams.rate < 1)) continue;
				gpac_codec = GF_CODECID_RAW;
				break;
			default: continue;
			}

			opid = gf_filter_pid_new(filter);
			if (!opid) continue;
			gf_filter_pid_set_property(opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_AUDIO));
			gf_filter_pid_set_property(opid, GF_PROP_PID_CODECID, &PROP_UINT(gpac_codec));
			/* Matroska gives no configuration for these, that a multiplexer
			 * would wait for: they are left to the filters that read it from the
			 * frames */
			gf_filter_pid_set_property(opid, GF_PROP_PID_UNFRAMED, &PROP_BOOL(
				(gpac_codec == GF_CODECID_AC3) || (gpac_codec == GF_CODECID_EAC3) || (gpac_codec == GF_CODECID_TRUEHD)));
			gf_filter_pid_set_property(opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(TIMESCALE));

			if (aparams.rate > 0)
				gf_filter_pid_set_property(opid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT((u32)aparams.rate));
			if (aparams.channels)
				gf_filter_pid_set_property(opid, GF_PROP_PID_NUM_CHANNELS, &PROP_UINT(aparams.channels));
			if (pcm)
			{
				ctx->tracks[i].rate = (u32)aparams.rate;
				ctx->tracks[i].swap = (nestegg_codec == NESTEGG_CODEC_PCM_BE) ? aparams.depth / 8 : 0;
				ctx->tracks[i].frame_size = aparams.channels * aparams.depth / 8;
				gf_filter_pid_set_property(opid, GF_PROP_PID_AUDIO_FORMAT, &PROP_UINT(pcm));
				gf_filter_pid_set_property(opid, GF_PROP_PID_TIMESCALE, &PROP_UINT((u32)aparams.rate));
			}

			/* the times of the blocks are rounded to the millisecond: without a
			 * duration, the length of the packets would be taken from them */
			if ((gpac_codec == GF_CODECID_AAC_MPEG4) && (aparams.rate > 0) && (nestegg_track_default_duration(ctx->demux, i, &duration) != 0))
				duration = (uint64_t)(1024 * 1000000000.0 / aparams.rate);

			/* Vorbis needs its three Xiph setup headers as decoder config, in
			 * the layout dec_vorbis.c reads back: a series of "u16 size +
			 * payload" blocks. nestegg has already split the CodecPrivate
			 * lacing into one item per header, so we just re-emit them.
			 * Opus needs none: its decoder only uses SAMPLE_RATE/NUM_CHANNELS
			 * (see the header comment of libopus/dec_opus.c). */
			if (gpac_codec == GF_CODECID_VORBIS)
			{
				unsigned int nb_items = 0, item;
				if ((nestegg_track_codec_data_count(ctx->demux, i, &nb_items) == 0) && nb_items)
				{
					GF_BitStream *bs = gf_bs_new(NULL, 0, GF_BITSTREAM_WRITE);
					u8 *dsi = NULL;
					u32 dsi_size = 0;
					for (item = 0; item < nb_items; item++)
					{
						unsigned char *hdr = NULL;
						size_t hdr_size = 0;
						if (nestegg_track_codec_data(ctx->demux, i, item, &hdr, &hdr_size) != 0) continue;
						if (!hdr_size || (hdr_size > 0xFFFF)) continue;
						gf_bs_write_u16(bs, (u32)hdr_size);
						gf_bs_write_data(bs, (const u8 *)hdr, (u32)hdr_size);
					}
					gf_bs_get_content(bs, &dsi, &dsi_size);
					gf_bs_del(bs);
					if (dsi_size)
						gf_filter_pid_set_property(opid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA_NO_COPY(dsi, dsi_size));
					else if (dsi)
						gf_free(dsi);
				}
			}
		}
		else continue;

		/* the configuration that MP4 gives too, which for FLAC goes without the
		 * four letters of the file, and for FFV1 without the header of AVI that
		 * older files put before it */
		if ((gpac_codec == GF_CODECID_AVC) || (gpac_codec == GF_CODECID_HEVC) || (gpac_codec == GF_CODECID_AAC_MPEG4) || (gpac_codec == GF_CODECID_FLAC) || (gpac_codec == GF_CODECID_FFV1))
		{
			unsigned char *dsi = NULL;
			size_t dsi_size = 0;
			if (nestegg_track_codec_data(ctx->demux, i, 0, &dsi, &dsi_size) == 0)
			{
				if ((gpac_codec == GF_CODECID_FLAC) && (dsi_size > 4) && !memcmp(dsi, "fLaC", 4))
				{
					dsi += 4;
					dsi_size -= 4;
				}
				if ((gpac_codec == GF_CODECID_FFV1) && (dsi_size >= 40) && !memcmp(dsi + 16, "FFV1", 4))
				{
					dsi += 40;
					dsi_size -= 40;
				}
				if (dsi_size)
					gf_filter_pid_set_property(opid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA((u8 *)dsi, (u32)dsi_size));
			}
		}

		ctx->tracks[i].opid = opid;
		ctx->tracks[i].head = head;
		ctx->tracks[i].head_size = (u32)head_size;
		ctx->tracks[i].reorder = ((gpac_codec == GF_CODECID_AVC) || (gpac_codec == GF_CODECID_HEVC)) ? GF_TRUE : GF_FALSE;
		if (duration || (nestegg_track_default_duration(ctx->demux, i, &duration) == 0))
			ctx->tracks[i].duration = duration;
		ctx->has_track = GF_TRUE;
	}

	if (!ctx->has_track)
	{
		GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[WebMDmx] No track that the player decodes found in WebM/Matroska container\n"));
	}

	return GF_OK;
}

/* Sends the first packet waiting. Its decoding time is the smallest of the
 * presentation times that are left: pictures are decoded in one order and shown
 * in another, at the same pace. That may be later than the picture is shown, so
 * that all are shown later by the same time, which the delay of the PID tells. */
static void video_packet(Track *tk)
{
	u32 i;
	GF_FilterPacket *pck = tk->wait[0];
	u64 dts;

	if (!tk->started)
	{
		/* the packets in order against the times in order */
		for (i = 0; i < tk->nb_wait; i++)
			if ((tk->times[i] > tk->cts[i]) && (tk->times[i] - tk->cts[i] > tk->shift))
				tk->shift = tk->times[i] - tk->cts[i];
		if (tk->shift)
			gf_filter_pid_set_property(tk->opid, GF_PROP_PID_DELAY, &PROP_LONGSINT(-(s64)tk->shift));
		tk->started = GF_TRUE;
	}
	dts = tk->times[0];
	if (dts > tk->cts[0] + tk->shift)
		dts = tk->cts[0] + tk->shift;
	if (dts < tk->last_dts)
		dts = tk->last_dts;
	tk->last_dts = dts;
	gf_filter_pck_set_dts(pck, dts);
	gf_filter_pck_set_cts(pck, (tk->cts[0] + tk->shift > dts) ? tk->cts[0] + tk->shift : dts);
	gf_filter_pck_send(pck);

	tk->nb_wait--;
	memmove(tk->wait, tk->wait + 1, tk->nb_wait * sizeof(tk->wait[0]));
	memmove(tk->cts, tk->cts + 1, tk->nb_wait * sizeof(tk->cts[0]));
	memmove(tk->times, tk->times + 1, tk->nb_wait * sizeof(tk->times[0]));
}

static GF_Err webmdmx_send_packets(GF_WebMDmxCtx *ctx)
{
	nestegg_packet *pkt;
	int res;

	while ((res = nestegg_read_packet(ctx->demux, &pkt)) > 0)
	{
		unsigned int track = 0, chunk, chunks = 0;
		uint64_t tstamp = 0;
		Track *tk;

		nestegg_packet_track(pkt, &track);
		tk = (track < ctx->nb_tracks) ? &ctx->tracks[track] : NULL;
		if (!tk || !tk->opid)
		{
			nestegg_free_packet(pkt);
			continue;
		}

		nestegg_packet_tstamp(pkt, &tstamp);
		nestegg_packet_count(pkt, &chunks);

		for (chunk = 0; chunk < chunks; chunk++)
		{
			u8 *chunk_data = NULL;
			size_t chunk_size = 0;
			GF_FilterPacket *dst_pck;
			u8 *output;
			u64 cts;
			u32 at;
			int key;

			if (nestegg_packet_data(pkt, chunk, &chunk_data, &chunk_size) != 0) continue;
			if (!chunk_size) continue;

			dst_pck = gf_filter_pck_new_alloc(tk->opid, tk->head_size + (u32)chunk_size, &output);
			if (!dst_pck) continue;

			if (tk->head_size)
				memcpy(output, tk->head, tk->head_size);
			memcpy(output + tk->head_size, chunk_data, chunk_size);
			/* the packets of a block follow each other, and the block gives the
			 * time of the first one only */
			cts = (tstamp + chunk * tk->duration) / (1000000000 / TIMESCALE);
			if (tk->frame_size)
			{
				/* the samples follow each other: the times of the blocks, rounded
				 * to the millisecond, only tell where they start and where some
				 * are missing */
				const u64 at_block = (u64)((double)tstamp * tk->rate / 1000000000.0 + 0.5);
				const u32 nb = (u32)(chunk_size / tk->frame_size);
				if (tk->swap > 1)
				{
					u32 b, n;
					for (n = 0; n < nb * tk->frame_size; n += tk->swap)
						for (b = 0; b < tk->swap; b++)
							output[tk->head_size + n + b] = chunk_data[n + tk->swap - 1 - b];
				}
				if (!chunk && ((at_block > tk->samples + tk->rate / 50) || !tk->started))
					tk->samples = at_block;
				tk->started = GF_TRUE;
				gf_filter_pck_set_cts(dst_pck, tk->samples);
				gf_filter_pck_set_duration(dst_pck, nb);
				gf_filter_pck_set_sap(dst_pck, GF_FILTER_SAP_1);
				gf_filter_pck_send(dst_pck);
				tk->samples += nb;
				continue;
			}
			/* rounded up, so that it never seems shorter than the packet */
			if (tk->duration)
				gf_filter_pck_set_duration(dst_pck, (u32)((tk->duration + 1000000000 / TIMESCALE - 1) / (1000000000 / TIMESCALE)));
			if (!tk->reorder)
			{
				gf_filter_pck_set_cts(dst_pck, cts);
				gf_filter_pck_set_sap(dst_pck, GF_FILTER_SAP_1);
				gf_filter_pck_send(dst_pck);
				continue;
			}
			key = nestegg_packet_has_keyframe(pkt);
			gf_filter_pck_set_sap(dst_pck, (key == NESTEGG_PACKET_HAS_KEYFRAME_FALSE) ? GF_FILTER_SAP_NONE : GF_FILTER_SAP_1);
			if (tk->nb_wait == REORDER)
				video_packet(tk);
			tk->wait[tk->nb_wait] = dst_pck;
			tk->cts[tk->nb_wait] = cts;
			for (at = tk->nb_wait; at && (tk->times[at - 1] > cts); at--)
				tk->times[at] = tk->times[at - 1];
			tk->times[at] = cts;
			tk->nb_wait++;
		}

		nestegg_free_packet(pkt);
	}

	{
		u32 i;
		for (i = 0; i < ctx->nb_tracks; i++)
		{
			while (ctx->tracks[i].nb_wait)
				video_packet(&ctx->tracks[i]);
			if (ctx->tracks[i].opid) gf_filter_pid_set_eos(ctx->tracks[i].opid);
		}
	}

	return GF_EOS;
}

static GF_Err webmdmx_process(GF_Filter *filter)
{
	GF_FilterPacket *pck;
	Bool start, end;
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)gf_filter_get_udta(filter);

	if (ctx->demux)
		return GF_EOS;

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck) return GF_OK;

	gf_filter_pck_get_framing(pck, &start, &end);
	gf_filter_pid_drop_packet(ctx->ipid);
	if (!end) return GF_OK;

	if (!ctx->src_url) {
		const GF_PropertyValue *p = gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_FILEPATH);
		if (!p) {
			GF_LOG(GF_LOG_ERROR, GF_LOG_MEDIA, ("[WebMDmx] No local file for source, cannot demultiplex\n"));
			return GF_NOT_SUPPORTED;
		}
		ctx->src_url = p->value.string;
	}
	{
		GF_Err e = webmdmx_open(filter, ctx);
		if (e) return e;
	}
	if (!ctx->has_track) return GF_EOS;
	return webmdmx_send_packets(ctx);
}

static void webmdmx_finalize(GF_Filter *filter)
{
	GF_WebMDmxCtx *ctx = (GF_WebMDmxCtx *)gf_filter_get_udta(filter);
	if (ctx->demux)
	{
		nestegg_destroy(ctx->demux);
		ctx->demux = NULL;
	}
	if (ctx->fp)
	{
		gf_fclose(ctx->fp);
		ctx->fp = NULL;
	}
	if (ctx->tracks)
	{
		u32 i;
		for (i = 0; i < ctx->nb_tracks; i++)
			drop_waiting(&ctx->tracks[i]);
		gf_free(ctx->tracks);
		ctx->tracks = NULL;
		ctx->nb_tracks = 0;
	}
}

/* The reframers of AC-3 and others find their frames inside these files: this
 * one has to say that they are its own. */
static const char *webmdmx_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	u32 i;

	if ((size < 32) || (data[0] != 0x1A) || (data[1] != 0x45) || (data[2] != 0xDF) || (data[3] != 0xA3))
		return NULL;
	*score = GF_FPROBE_SUPPORTED;
	for (i = 4; (i < 60) && (i + 4 <= size); i++)
		if (!memcmp(data + i, "webm", 4))
			return "video/webm";
	return "video/x-matroska";
}

#define WEBM_MIMES "video/webm|audio/webm|video/x-matroska|audio/x-matroska|video/matroska|application/x-matroska"

static const GF_FilterCapability WebMDmxCaps[] =
	{
		/* one set for all tracks: a file is only looked up in the first set that
		 * takes it, so that sound in a second one is never found when filters are
		 * loaded on demand. AC-3, E-AC-3 and TrueHD are unframed, see
		 * webmdmx_open: a reframer may come in between, which cannot be told here
		 * without telling it of the others. */
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "webm|mkv"),
		/* the MIME types are needed: once a server gives one, GPAC no longer
		 * trusts the extension. The other demultiplexers declare theirs too. */
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, WEBM_MIMES),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_AV1),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_VP8),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_VP9),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_AVC),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_HEVC),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_FFV1),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_VORBIS),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_OPUS),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_AAC_MPEG4),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_FLAC),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG_AUDIO),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_AC3),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_EAC3),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_TRUEHD),
		{0},
		/* raw sound, once the file is open only: told before, the graph would be
		 * built without the decoder that the other codecs need, and not told at all,
		 * nothing could bring it to what the sound card takes. A file with raw sound
		 * alone finds no way out. */
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "webm|mkv"),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, WEBM_MIMES),
		CAP_UINT(GF_CAPS_OUTPUT_LOADED_FILTER, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_OUTPUT_LOADED_FILTER, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister WebMDmxRegister = {
	.name = "webmdmx",
	GF_FS_SET_DESCRIPTION("WebM/Matroska demultiplexer")
		GF_FS_SET_HELP("This filter demultiplexes WebM and Matroska files using nestegg: the first video track, in AV1, VP8, VP9, H.264, HEVC or FFV1, and every audio track in Vorbis, Opus, AAC, FLAC, MP3, AC-3, E-AC-3, Dolby TrueHD, MLP or, beside a picture, PCM, for the filters that decode them.")
			.private_size = sizeof(GF_WebMDmxCtx),
	SETCAPS(WebMDmxCaps),
	.configure_pid = webmdmx_configure_pid,
	.probe_data = webmdmx_probe_data,
	.process = webmdmx_process,
	.process_event = webmdmx_process_event,
	.finalize = webmdmx_finalize,
};

const GF_FilterRegister * EMSCRIPTEN_KEEPALIVE webmdmx_register(GF_FilterSession *session)
{
	return &WebMDmxRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_webmdmx(void) {
    gf_filter_auto_register("webmdmx", webmdmx_register);
}
