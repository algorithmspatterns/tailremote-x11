/* Manual pipeline test: X11 capture -> hardware encoder -> Annex-B file (decode with ffmpeg). */
#include "tr_capture.h"
#include "tr_encoder.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static tr_encoder_t *enc;
static FILE *out;
static int pkts, frames, keyframes;
static size_t bytes;
static double enc_ms;

static void on_pkt(const tr_encoded_pkt_t *p, void *ud) {
    (void)ud;
    fwrite(p->data, 1, p->size, out);
    pkts++; bytes += p->size; enc_ms += p->encode_ms; keyframes += p->is_keyframe;
}

static void on_frame(const tr_frame_t *f, void *ud) {
    (void)ud;
    if (!enc) {
        tr_encoder_cfg_t c; memset(&c, 0, sizeof c);
        c.codec = getenv("H264") ? TR_CODEC_H264 : TR_CODEC_HEVC;
        c.width = f->width; c.height = f->height; c.fps = 60; c.bitrate_bps = 12000000; c.h264_profile_idc = 100;
        enc = tr_encoder_create(&c, on_pkt, NULL);
        if (!enc) { fprintf(stderr, "encoder create failed\n"); exit(1); }
        printf("encoder backend: %s\n", tr_encoder_backend_name(enc));
    }
    if (tr_encoder_encode(enc, f, frames == 0) != 0) fprintf(stderr, "encode error\n");
    frames++;
}

int main(int argc, char **argv) {
    out = fopen(argc > 1 ? argv[1] : "out.bit", "wb");
    tr_capture_t *cap = tr_capture_create(NULL, 60, on_frame, NULL);
    if (!cap || tr_capture_start(cap) != 0) return 1;
    sleep(3);
    tr_capture_destroy(cap);
    printf("frames=%d packets=%d keyframes=%d bytes=%zu avg_encode=%.2f ms\n",
           frames, pkts, keyframes, bytes, pkts ? enc_ms / pkts : 0.0);
    tr_encoder_destroy(enc);
    fclose(out);
    return 0;
}
