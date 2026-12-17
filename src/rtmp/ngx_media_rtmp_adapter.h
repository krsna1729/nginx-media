#ifndef NGX_MEDIA_RTMP_ADAPTER_H
#define NGX_MEDIA_RTMP_ADAPTER_H

#include "ngx_media.h"
#include "ngx_media_rtmp_wire.h"

/*
 * RTMP adapter (goal doc 12): converts between the RTMP/FLV framing and the
 * protocol-neutral encoded media the core carries.
 *
 * The core representation is the MPEG-TS one used by the SRT ingest path:
 * H.264/H.265 payloads are Annex B and AAC payloads carry ADTS headers, with
 * the codec configuration (avcC / AudioSpecificConfig) delivered once as a
 * config frame.  Publishers therefore convert on the way in and players
 * convert on the way out, and every consumer downstream (TS muxer, HLS,
 * recording, SRT output) stays framing-agnostic.
 */

#define NGX_MEDIA_RTMP_TIMESCALE          90   /* ms to 90 kHz */

/* FLV video frame types */
#define NGX_MEDIA_RTMP_FRAME_KEYFRAME     1
#define NGX_MEDIA_RTMP_FRAME_INTER        2

/* FLV video codec ids */
#define NGX_MEDIA_RTMP_CODEC_AVC          7
#define NGX_MEDIA_RTMP_CODEC_ENHANCED     15   /* E-RTMP extended header */

/*
 * Enhanced RTMP (E-RTMP).  A video tag whose first byte has the high bit set
 * carries an extended header instead of the legacy codec id:
 *
 *   data[0] = 0x80 | (frame type << 4) | packet type
 *   data[1..4] = fourcc ("avc1", "hvc1", "av01", ...)
 *
 * and the payload after the fourcc depends on the packet type.  The frame
 * type nibble must be masked with 0x07: the flag shares that byte, so a
 * keyframe sequence start arrives as 0x90 and an inter coded frame as 0xa1.
 */
#define NGX_MEDIA_RTMP_EX_HEADER_FLAG     0x80
#define NGX_MEDIA_RTMP_FRAME_MASK         0x07

#define NGX_MEDIA_RTMP_EX_SEQUENCE_START  0
#define NGX_MEDIA_RTMP_EX_CODED_FRAMES    1
#define NGX_MEDIA_RTMP_EX_SEQUENCE_END    2
#define NGX_MEDIA_RTMP_EX_CODED_FRAMES_X  3   /* no composition time */
#define NGX_MEDIA_RTMP_EX_METADATA        4

/* frame type 5 is a command frame, which only ever carries metadata */
#define NGX_MEDIA_RTMP_FRAME_COMMAND      5

/* FLV audio format (AAC) */
#define NGX_MEDIA_RTMP_SOUND_AAC          10

/* AVC packet types */
#define NGX_MEDIA_RTMP_AVC_SEQUENCE       0
#define NGX_MEDIA_RTMP_AVC_NALU           1
#define NGX_MEDIA_RTMP_AVC_END_SEQUENCE   2

/* AAC packet types */
#define NGX_MEDIA_RTMP_AAC_SEQUENCE       0
#define NGX_MEDIA_RTMP_AAC_RAW            1

/*
 * The largest AudioSpecificConfig a publisher may announce.  A FLV audio
 * sequence header carries two bytes of flags before the config, so the whole
 * sequence header stays inside the 1 KiB preparation buffer; normal AAC
 * configs are two bytes (plus optional extensions), while a 16 MiB RTMP
 * message can otherwise carry an arbitrary config blob.
 */
#define NGX_MEDIA_RTMP_ASC_MAX            1021

#define NGX_MEDIA_RTMP_MAX_PARAM_SETS     4

/* parsed AVCDecoderConfigurationRecord; the strings alias the input */
typedef struct {
    ngx_uint_t  version;
    ngx_uint_t  profile;
    ngx_uint_t  compatibility;
    ngx_uint_t  level;
    ngx_uint_t  nal_length_size;      /* bytes, 1..4 */

    ngx_str_t   sps[NGX_MEDIA_RTMP_MAX_PARAM_SETS];
    ngx_uint_t  nsps;
    ngx_str_t   pps[NGX_MEDIA_RTMP_MAX_PARAM_SETS];
    ngx_uint_t  npps;
} ngx_media_rtmp_avcc_t;

/*
 * HEVCDecoderConfigurationRecord (hvcC): the same array-of-NAL-units tail as
 * avcC, behind a longer fixed header.  It carries VPS/SPS/PPS in one record.
 */
typedef struct {
    ngx_uint_t  version;
    ngx_uint_t  nal_length_size;
    ngx_uint_t  profile_space;
    ngx_uint_t  profile_idc;
    ngx_uint_t  level;

    ngx_str_t   vps[NGX_MEDIA_RTMP_MAX_PARAM_SETS];
    ngx_uint_t  nvps;
    ngx_str_t   sps[NGX_MEDIA_RTMP_MAX_PARAM_SETS];
    ngx_uint_t  nsps;
    ngx_str_t   pps[NGX_MEDIA_RTMP_MAX_PARAM_SETS];
    ngx_uint_t  npps;
} ngx_media_rtmp_hvcc_t;

ngx_int_t ngx_media_rtmp_hvcc_parse(const u_char *data, size_t len,
    ngx_media_rtmp_hvcc_t *out);
ngx_int_t ngx_media_rtmp_hvcc_build(const ngx_media_rtmp_hvcc_t *hvcc,
    u_char *dst, size_t capacity, size_t *out_len);
size_t ngx_media_rtmp_hvcc_annexb_size(const ngx_media_rtmp_hvcc_t *hvcc);
ngx_int_t ngx_media_rtmp_hvcc_to_annexb(const ngx_media_rtmp_hvcc_t *hvcc,
    u_char *dst, size_t capacity, size_t *out_len);

/* parsed AudioSpecificConfig fields */
typedef struct {
    ngx_uint_t  object_type;
    ngx_uint_t  sample_rate_index;
    ngx_uint_t  sample_rate;
    ngx_uint_t  channels;
} ngx_media_rtmp_asc_t;

ngx_int_t ngx_media_rtmp_avcc_parse(const u_char *data, size_t len,
    ngx_media_rtmp_avcc_t *out);
ngx_int_t ngx_media_rtmp_avcc_build(const ngx_media_rtmp_avcc_t *avcc,
    u_char *dst, size_t capacity, size_t *out_len);

/* parameter sets as one Annex B blob (start codes), as the TS path carries */
size_t ngx_media_rtmp_avcc_annexb_size(const ngx_media_rtmp_avcc_t *avcc);
ngx_int_t ngx_media_rtmp_avcc_to_annexb(const ngx_media_rtmp_avcc_t *avcc,
    u_char *dst, size_t capacity, size_t *out_len);

ngx_int_t ngx_media_rtmp_asc_parse(const u_char *data, size_t len,
    ngx_media_rtmp_asc_t *out);
ngx_int_t ngx_media_rtmp_asc_build(const ngx_media_rtmp_asc_t *asc,
    u_char *dst, size_t capacity, size_t *out_len);

/*
 * AVCC (length prefixed NAL units) to Annex B and back.  The caller sizes the
 * destination with ngx_media_rtmp_avcc_to_annexb_size() style helpers:
 * Annex B adds one start code per NAL unit, AVCC removes one.
 */
ngx_int_t ngx_media_rtmp_avcc_payload_to_annexb(const u_char *src, size_t len,
    ngx_uint_t nal_length_size, u_char *dst, size_t capacity, size_t *out_len);
ngx_int_t ngx_media_rtmp_annexb_payload_to_avcc(const u_char *src, size_t len,
    ngx_uint_t nal_length_size, u_char *dst, size_t capacity, size_t *out_len);

/* FLV message bodies */
ngx_int_t ngx_media_rtmp_flv_video(u_char *dst, size_t capacity,
    size_t *out_len, ngx_uint_t keyframe, int32_t composition_time,
    const u_char *data, size_t len);
ngx_int_t ngx_media_rtmp_flv_audio(u_char *dst, size_t capacity,
    size_t *out_len, ngx_uint_t aac_sequence, const u_char *data, size_t len);

/* publisher (ingest) state */
typedef struct {
    ngx_media_trackset_t  tracks;
    ngx_uint_t            video_track;      /* index in tracks */
    ngx_uint_t            audio_track;
    unsigned              have_video:1;
    unsigned              have_audio:1;

    ngx_media_rtmp_avcc_t avcc;
    ngx_uint_t            have_avcc;

    ngx_media_rtmp_hvcc_t hvcc;          /* enhanced RTMP hvc1 publishers */
    ngx_uint_t            have_hvcc;

    ngx_media_rtmp_asc_t  asc;
    ngx_uint_t            have_asc;

    int64_t               last_dts;      /* for config frames */

    ngx_uint_t            frames;
    ngx_uint_t            configs;
    ngx_uint_t            errors;
    ngx_uint_t            skipped;
} ngx_media_rtmp_publisher_t;

typedef ngx_int_t (*ngx_media_rtmp_frame_pt)(void *ctx,
    const ngx_media_frame_t *frame);
typedef ngx_int_t (*ngx_media_rtmp_tracks_pt)(void *ctx,
    const ngx_media_trackset_t *tracks);

ngx_int_t ngx_media_rtmp_publisher_init(ngx_media_rtmp_publisher_t *pub,
    ngx_log_t *log);
void ngx_media_rtmp_publisher_destroy(ngx_media_rtmp_publisher_t *pub);

/*
 * Feeds one RTMP audio or video message.  Config messages produce a config
 * frame and a track notification; media messages produce one frame.  A
 * message that cannot be converted (unsupported codec, missing config) is
 * counted and skipped, never fatal.
 */
ngx_int_t ngx_media_rtmp_publisher_feed(ngx_media_rtmp_publisher_t *pub,
    ngx_uint_t type, uint32_t timestamp_ms, const u_char *data, size_t len,
    ngx_media_rtmp_frame_pt frame_cb, ngx_media_rtmp_tracks_pt tracks_cb,
    void *ctx);

/* --- player (output) side ------------------------------------------------ */

/*
 * One converted program message.  The payload is the FLV body (flags,
 * composition time and AVCC framed media) built once per program and shared
 * by every RTMP player; only chunk headers are per connection (goal 12.1).
 */
typedef struct {
    ngx_media_buf_t  *payload;
    ngx_uint_t        type;          /* NGX_MEDIA_RTMP_MSG_AUDIO / VIDEO */
    ngx_uint_t        track;
    uint32_t          timestamp;     /* milliseconds */
    uint64_t          sequence;
    unsigned          keyframe:1;
    unsigned          config:1;
} ngx_media_rtmp_media_t;

#define NGX_MEDIA_RTMP_FANOUT_UNITS  1024

typedef struct {
    ngx_media_rtmp_media_t  units[NGX_MEDIA_RTMP_FANOUT_UNITS];
    ngx_uint_t              capacity;
    uint64_t                head;        /* next sequence to write */
    uint64_t                tail;        /* oldest retained sequence */
    uint64_t                dropped;
    uint64_t                converted;
    size_t                  bytes;
    size_t                  max_bytes;
} ngx_media_rtmp_fanout_t;

void ngx_media_rtmp_fanout_init(ngx_media_rtmp_fanout_t *fan,
    ngx_uint_t capacity, size_t max_bytes);
void ngx_media_rtmp_fanout_destroy(ngx_media_rtmp_fanout_t *fan);

/* takes a reference on the payload */
ngx_int_t ngx_media_rtmp_fanout_push(ngx_media_rtmp_fanout_t *fan,
    ngx_uint_t type, ngx_uint_t track, uint32_t timestamp,
    ngx_media_buf_t *payload, ngx_uint_t keyframe, ngx_uint_t config);

/* the oldest retained unit whose sequence is >= from */
const ngx_media_rtmp_media_t *ngx_media_rtmp_fanout_next(
    const ngx_media_rtmp_fanout_t *fan, uint64_t from);

uint64_t ngx_media_rtmp_fanout_head(const ngx_media_rtmp_fanout_t *fan);

/* --- program preparation (output) ---------------------------------------- */

/*
 * Converts program frames into the FLV messages RTMP players consume.  The
 * conversion happens once per program: every player reads the same units, so
 * no receiver copies media bytes (goal doc 12.1).  Sequence headers are
 * emitted whenever the program's codec configuration changes.
 */
typedef struct {
    ngx_media_rtmp_fanout_t  fan;
    ngx_media_trackset_t    *tracks;      /* borrowed, the program's contract */
    ngx_media_rtmp_avcc_t    avcc;
    ngx_uint_t               have_avcc;
    ngx_media_rtmp_asc_t     asc;
    ngx_uint_t               have_asc;
    ngx_uint_t               nal_length_size;
    ngx_uint_t               errors;
    ngx_uint_t               skipped;
} ngx_media_rtmp_prepare_t;

void ngx_media_rtmp_prepare_init(ngx_media_rtmp_prepare_t *prep,
    ngx_uint_t units, size_t max_bytes);
void ngx_media_rtmp_prepare_destroy(ngx_media_rtmp_prepare_t *prep);

/* emits the FLV sequence headers of a newly active program contract */
ngx_int_t ngx_media_rtmp_prepare_announce(ngx_media_rtmp_prepare_t *prep,
    ngx_media_trackset_t *tracks);

/* turns a program frame into one shared unit; config frames only announce */
ngx_int_t ngx_media_rtmp_prepare_frame(ngx_media_rtmp_prepare_t *prep,
    const ngx_media_frame_t *frame);

#endif /* NGX_MEDIA_RTMP_ADAPTER_H */
