#include "modes.h"

#include <math.h>
#include <string.h>

char *
vc_merge_output (const char *first, char **part_path)
{
    g_autofree char *dir = g_path_get_dirname (first);
    g_autofree char *base = g_path_get_basename (first);
    char *dot = strrchr (base, '.');
    gboolean mkv = dot != NULL && (g_ascii_strcasecmp (dot, ".mkv") == 0 || g_ascii_strcasecmp (dot, ".webm") == 0);
    if (dot != NULL && dot != base)
        *dot = '\0';
    if (part_path != NULL) {
        g_autofree char *part_name = g_strdup_printf (".%s-merged.part.%s", base, mkv ? "mkv" : "mp4");
        *part_path = g_build_filename (dir, "merged", part_name, NULL);
    }
    g_autofree char *name = g_strdup_printf ("%s-merged.%s", base, mkv ? "mkv" : "mp4");
    return g_build_filename (dir, "merged", name, NULL);
}

char *
vc_merge_problem (char *const *paths, VcProbe *const *probes, guint n)
{
    if (n < 2)
        return g_strdup ("Choose at least two videos to join");
    for (guint i = 0; i < n; i++) {
        if (probes[i] == NULL)
            return g_strdup_printf ("Clip %u can't be read", i + 1);
        if (strpbrk (paths[i], "\r\n") != NULL)
            return g_strdup_printf ("Clip %u has a line break in its name", i + 1);
        if (probes[i]->duration <= 0)
            return g_strdup_printf ("Clip %u has no known length", i + 1);
    }
    return NULL;
}

/* shortcut: audio codec and rate aren't compared (the probe doesn't keep them), only whether there is
 * audio; a mismatch there makes the stream-copy join fail and the row shows ffmpeg's message. */
char *
vc_merge_mismatch (VcProbe *const *probes, guint n)
{
    const VcProbe *f = probes[0];
    for (guint i = 1; i < n; i++) {
        const VcProbe *p = probes[i];
        const char *what = g_strcmp0 (p->codec, f->codec) != 0 ? "codec"
                           : p->width != f->width || p->height != f->height ? "size"
                           : fabs (p->fps - f->fps) > 0.01 ? "frame rate"
                           : g_strcmp0 (p->pix_fmt, f->pix_fmt) != 0 ? "pixel format"
                           : p->rotation != f->rotation ? "rotation"
                           : p->has_audio != f->has_audio ? "audio" : NULL;
        if (what != NULL)
            return g_strdup_printf ("Clip %u has a different %s from clip 1", i + 1, what);
    }
    return NULL;
}

/* Every clip scaled (letterboxed) to the first one's display size and frame rate, then joined and
 * encoded as H.264 + AAC. A clip without audio gets silence when another has some. */
static char **
reencode_argv (char *const *paths, VcProbe *const *probes, guint n, const char *part)
{
    const VcProbe *f = probes[0];
    gboolean turned = abs (f->rotation) % 180 == 90;   /* autorotate runs before the filters */
    int w = (turned ? f->height : f->width) / 2 * 2, h = (turned ? f->width : f->height) / 2 * 2;
    double fps = f->fps > 0 ? f->fps : 30;
    gboolean audio = FALSE;
    for (guint i = 0; i < n; i++)
        audio |= probes[i]->has_audio;

    GStrvBuilder *b = g_strv_builder_new ();
    g_strv_builder_add_many (b, "ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "error", "-nostats",
                             "-progress", "pipe:1", "-y", NULL);
    for (guint i = 0; i < n; i++)
        g_strv_builder_add_many (b, "-i", paths[i], NULL);
    GString *fc = g_string_new (NULL), *join = g_string_new (NULL);
    guint extra = n;   /* the next input index: silence inputs follow the clips */
    for (guint i = 0; i < n; i++) {
        g_autofree char *tonemap = vc_tonemap_chain (probes[i]);
        g_string_append_printf (fc, "[%u:v:0]%s%s"
                                "scale=%d:%d:force_original_aspect_ratio=decrease,"
                                "pad=%d:%d:(ow-iw)/2:(oh-ih)/2,setsar=1,fps=%.6f,format=yuv420p[v%u];",
                                i, tonemap != NULL ? tonemap : "", tonemap != NULL ? "," : "",
                                w, h, w, h, fps, i);
        g_string_append_printf (join, "[v%u]", i);
        if (!audio)
            continue;
        guint src = i;
        if (!probes[i]->has_audio) {
            g_autofree char *dur = g_strdup_printf ("%.3f", probes[i]->duration);
            g_strv_builder_add_many (b, "-f", "lavfi", "-t", dur, "-i", "anullsrc=r=48000:cl=stereo", NULL);
            src = extra++;
        }
        g_string_append_printf (fc, "[%u:a:0]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a%u];",
                                src, i);
        g_string_append_printf (join, "[a%u]", i);
    }
    g_string_append_printf (fc, "%sconcat=n=%u:v=1:a=%d[v]%s", join->str, n, audio ? 1 : 0, audio ? "[a]" : "");
    g_strv_builder_add_many (b, "-filter_complex", fc->str, "-map", "[v]", NULL);
    if (audio)
        g_strv_builder_add_many (b, "-map", "[a]", "-c:a", "aac", "-b:a", "160k", NULL);
    g_strv_builder_add_many (b, "-c:v", "libx264", "-preset", "medium", "-crf", "18", "-pix_fmt", "yuv420p",
                             "-map_chapters", "-1", NULL);
    if (g_str_has_suffix (part, ".mp4"))
        g_strv_builder_add_many (b, "-movflags", "+faststart", NULL);
    g_strv_builder_add (b, part);
    g_string_free (fc, TRUE);
    g_string_free (join, TRUE);
    char **argv = g_strv_builder_end (b);
    g_strv_builder_unref (b);
    return argv;
}

/* The stream-copy join: the clips go in as a data: list, so there is no temp file to clean up. Its
 * entries need a file: prefix, or the demuxer resolves them against the data: URL. */
static char **
copy_argv (char *const *paths, guint n, const char *part)
{
    GString *list = g_string_new (NULL);
    for (guint i = 0; i < n; i++) {
        g_auto (GStrv) pieces = g_strsplit (paths[i], "'", -1);
        g_autofree char *quoted = g_strjoinv ("'\\''", pieces);
        g_string_append_printf (list, "file 'file:%s'\n", quoted);
    }
    g_autofree char *b64 = g_base64_encode ((const guchar *) list->str, list->len);
    g_autofree char *url = g_strconcat ("data:text/plain;base64,", b64, NULL);
    g_string_free (list, TRUE);

    GStrvBuilder *b = g_strv_builder_new ();
    g_strv_builder_add_many (b, "ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "error", "-nostats",
                             "-progress", "pipe:1", "-y", "-f", "concat", "-safe", "0",
                             "-protocol_whitelist", "file,data", "-i", url, "-map", "0:v", "-map", "0:a?",
                             "-c", "copy", NULL);
    if (g_str_has_suffix (part, ".mp4"))
        g_strv_builder_add_many (b, "-movflags", "+faststart", NULL);
    g_strv_builder_add (b, part);
    char **argv = g_strv_builder_end (b);
    g_strv_builder_unref (b);
    return argv;
}

GPtrArray *
vc_merge_steps (char *const *paths, VcProbe *const *probes, guint n, gboolean reencode, char **skip_reason)
{
    *skip_reason = vc_merge_problem (paths, probes, n);
    if (*skip_reason != NULL)
        return NULL;
    if (!reencode && (*skip_reason = vc_merge_mismatch (probes, n)) != NULL)
        return NULL;   /* never a silent re-encode */
    char *part = NULL;
    char *out = vc_merge_output (paths[0], &part);
    if (g_file_test (out, G_FILE_TEST_EXISTS)) {
        g_autofree char *base = g_path_get_basename (out);
        g_autofree char *display = g_filename_display_name (base);
        *skip_reason = g_strdup_printf ("merged/%s exists", display);
        g_free (out);
        g_free (part);
        return NULL;
    }
    double total = 0;
    for (guint i = 0; i < n; i++)
        total += probes[i]->duration;

    VcStep *s = g_new0 (VcStep, 1);
    s->argv = reencode ? reencode_argv (paths, probes, n, part) : copy_argv (paths, n, part);
    s->part = part;
    s->output = out;
    s->progress = TRUE;
    s->duration = total;
    GPtrArray *steps = g_ptr_array_new_with_free_func ((GDestroyNotify) vc_step_free);
    g_ptr_array_add (steps, s);
    return steps;
}
