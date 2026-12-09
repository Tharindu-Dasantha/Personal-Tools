#pragma once

#include <glib.h>

typedef struct {
    const char *label;   /* "720p" */
    int max_short_side;  /* inclusive upper bound */
    int crf;
    int gpu_qp;          /* hevc_vaapi CQP that matches `crf` (LOG.md, R8) */
    int audio_kbps;
} VcClass;

typedef struct {
    int width, height;
    char *codec;
    char *pix_fmt;
    /* NULL when ffprobe reports nothing or "unknown" */
    char *color_primaries, *color_transfer, *color_space;
    double duration;     /* seconds, 0 when unknown */
    double fps;          /* average frame rate, 0 when unknown */
    int video_kbps;      /* the video stream's own bitrate, 0 when unknown (often in MKV) */
    int rotation;        /* display rotation in degrees as ffprobe reports it (phones: -90), 0 if none */
    int aac_kbps;        /* > 0: every audio stream is AAC, and this is the highest bitrate */
    guint n_subtitles;
    gboolean has_mov_text;
    gboolean has_audio;  /* at least one audio stream */
} VcProbe;

#define VC_ERROR (vc_error_quark ())
GQuark vc_error_quark (void);

/* NULL-terminated. VC_PRESET_GPU (first) is the Intel GPU encoder; the rest are x265 presets. */
extern const char *const VC_PRESETS[];
#define VC_PRESET_GPU "gpu"
#define VC_DEFAULT_PRESET "medium"

typedef struct {
    const char *preset;   /* a VC_PRESETS name */
    gboolean keep_subs;
    int max_short_side;   /* 0: keep the size; else downscale so the short side is at most this */
    int max_fps;          /* 0: keep the frame rate; else cap it */
    int max_width;        /* web: 0 = original; else scale wider video down to this display width */
    gboolean no_audio;    /* web */
    double fps;           /* frames: 0 = every frame (source rate) */
    double start, end;    /* frames: seconds; end 0 = to the end */
    gboolean webp;        /* frames: WebP, else JPG */
    int quality;          /* frames: 1..100 */
    guint64 target_bytes; /* compress: 0 = same quality (CRF); else fit under this size (two-pass x265) */
} VcOptions;

const VcClass *vc_class_for (int width, int height);
gboolean vc_is_video_name (const char *name);

char **vc_build_ffprobe_argv (const char *input);
VcProbe *vc_parse_probe (const char *text, GError **error);
void vc_probe_free (VcProbe *probe);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (VcProbe, vc_probe_free)
gboolean vc_probe_is_10bit (const VcProbe *probe);
gboolean vc_probe_is_hdr (const VcProbe *probe);

char *vc_output_path (const char *input, gboolean keep_subs, char **part_path);
/* The class that sets quality and audio bitrate: the output size's, after any downscale. */
const VcClass *vc_output_class (const VcProbe *probe, const VcOptions *opt);
char **vc_build_ffmpeg_argv (const char *input, const char *output, const VcProbe *probe,
                             const VcOptions *opt);
/* Pass 1 or 2 of a two-pass encode (opt->target_bytes set): pass 1 only writes x265's stats to
 * `passlog`, pass 2 reads them and writes `output`. Pass 0 is vc_build_ffmpeg_argv. */
char **vc_build_ffmpeg_pass_argv (const char *input, const char *output, const VcProbe *probe,
                                  const VcOptions *opt, int pass, const char *passlog);
/* The video bitrate (kbps) that fits opt->target_bytes after the audio and a margin; 0 when the
 * target is off, the duration is unknown, or the bitrate would be too low to watch. */
int vc_target_video_kbps (const VcProbe *probe, const VcOptions *opt);
/* Why a video can't be aimed at opt->target_bytes ("Already smaller", "Too long for the size",
 * "Length unknown"), or NULL when it can, or the target is off. */
const char *vc_target_problem (const VcProbe *probe, guint64 src_bytes, const VcOptions *opt);
/* Argv for a short GPU test encode of `probe`'s video at `opt`'s size and frame rate; raw HEVC goes
 * to stdout, so its byte count over `*seconds` gives the real bitrate for vc_estimate_from_sample. */
char **vc_build_sample_argv (const char *input, const VcProbe *probe, const VcOptions *opt,
                             double *seconds);
/* Argv for a 1-frame test encode; exit 0 means the GPU encoder works on this machine. */
char **vc_build_gpu_test_argv (void);
gboolean vc_parse_progress_line (const char *line, double duration, double *fraction);
gboolean vc_output_is_worth_keeping (guint64 src_bytes, guint64 out_bytes);
gboolean vc_should_trash_original (gboolean opt_on, gboolean exit_ok, double src_dur,
                                   double out_dur, gboolean kept);
char *vc_format_duration (double seconds);
void vc_preset_factors (const char *preset, double *time_vs_medium, double *size_vs_medium);
/* Rough compressed size in bytes, never above src_bytes; 0 when the duration is unknown. */
guint64 vc_estimate_size (const VcProbe *probe, guint64 src_bytes, const VcOptions *opt);
/* Like vc_estimate_size, from a sample's measured GPU video bitrate instead of the class guess. */
guint64 vc_estimate_from_sample (const VcProbe *probe, guint64 src_bytes, const VcOptions *opt,
                                 double gpu_video_kbps);
/* FALSE only when the estimate is known (not 0) and says the output would not be kept. */
gboolean vc_worth_encoding (guint64 src_bytes, guint64 estimate);
/* Output pixels × frames, after Max size and Max fps: what encode time scales with. 0 when the
 * duration is unknown. */
double vc_output_pixel_frames (const VcProbe *probe, const VcOptions *opt);
/* Rough encode seconds at `opt`, from this machine's measured speeds in output pixel-frames per
 * second: x265 at medium, and the GPU (0 = not measured yet: x265's speed × the GPU time factor).
 * 0 when the duration is unknown. */
double vc_estimate_seconds (const VcProbe *probe, const VcOptions *opt, double medium_pps, double gpu_pps);
/* Flatpak: TRUE for a file the document portal shared on its own, `<doc_root>/<id>/name`, as it
 * does for files picked outside the folders the app may see. Its folder can't be written, so no
 * compressed/ can go beside it. A file inside a shared folder (`<doc_root>/<id>/dir/name`) is FALSE. */
gboolean vc_is_lone_document (const char *path, const char *doc_root);
/* "h264" → "H.264", "hevc" → "HEVC"; unknown names are upper-cased. */
char *vc_codec_label (const char *codec);
/* "Less than a minute left", "About 9 min left", "About 1 h left", "About 1 h 20 min left". */
char *vc_format_time_left (double seconds);
