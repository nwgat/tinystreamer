#ifndef MKV_MUX_H
#define MKV_MUX_H

#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* --- Minimal H.264 SPS Width/Height Parser (handles 00 00 03 RBSP) --- */
struct SpsBitReader {
    const uint8_t *data;
    size_t len;
    size_t bit_pos;
};

static uint32_t sps_read_bits(struct SpsBitReader *r, int n) {
    uint32_t val = 0;
    for (int i = 0; i < n; i++) {
        size_t byte_idx = r->bit_pos >> 3;
        if (byte_idx >= r->len) return 0;
        val = (val << 1) | ((r->data[byte_idx] >> (7 - (r->bit_pos & 7))) & 1U);
        r->bit_pos++;
    }
    return val;
}

static uint32_t sps_read_ue(struct SpsBitReader *r) {
    int zeros = 0;
    while (zeros < 32 && (r->bit_pos >> 3) < r->len && sps_read_bits(r, 1) == 0) {
        zeros++;
    }
    if (zeros == 0) return 0;
    return ((1U << zeros) - 1U) + sps_read_bits(r, zeros);
}

static int32_t sps_read_se(struct SpsBitReader *r) {
    uint32_t v = sps_read_ue(r);
    return (v & 1U) ? (int32_t)((v + 1U) >> 1) : -(int32_t)(v >> 1);
}

static void sps_parse_dimensions(const uint8_t *sps_raw, size_t sps_len,
                                 uint32_t *out_w, uint32_t *out_h) {
    *out_w = 1920;
    *out_h = 1080;
    if (sps_len < 5) return;

    /* Strip NAL header byte and emulation prevention bytes (00 00 03) */
    uint8_t rbsp[512];
    size_t rlen = 0;
    for (size_t i = 1; i < sps_len && rlen < sizeof(rbsp); i++) {
        if (i >= 3 && sps_raw[i] == 0x03 &&
            sps_raw[i - 1] == 0x00 && sps_raw[i - 2] == 0x00) {
            continue;
        }
        rbsp[rlen++] = sps_raw[i];
    }

    struct SpsBitReader r = {.data = rbsp, .len = rlen, .bit_pos = 0};
    uint32_t profile_idc = sps_read_bits(&r, 8);
    sps_read_bits(&r, 16); /* constraint flags + level_idc */
    sps_read_ue(&r);       /* seq_parameter_set_id */

    uint32_t chroma_format_idc = 1;
    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
        profile_idc == 86  || profile_idc == 118 || profile_idc == 128 ||
        profile_idc == 138 || profile_idc == 139 || profile_idc == 134) {
        chroma_format_idc = sps_read_ue(&r);
        if (chroma_format_idc == 3) sps_read_bits(&r, 1);
        sps_read_ue(&r); /* bit_depth_luma_minus8 */
        sps_read_ue(&r); /* bit_depth_chroma_minus8 */
        sps_read_bits(&r, 1); /* qpprime_y_zero_transform_bypass_flag */
        if (sps_read_bits(&r, 1)) { /* seq_scaling_matrix_present_flag */
            int cnt = (chroma_format_idc != 3) ? 8 : 12;
            for (int i = 0; i < cnt; i++) {
                if (sps_read_bits(&r, 1)) {
                    int sz = (i < 6) ? 16 : 64;
                    int last = 8, next = 8;
                    for (int j = 0; j < sz; j++) {
                        if (next != 0) next = (last + sps_read_se(&r) + 256) % 256;
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }

    sps_read_ue(&r); /* log2_max_frame_num_minus4 */
    uint32_t poc_type = sps_read_ue(&r);
    if (poc_type == 0) {
        sps_read_ue(&r); /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (poc_type == 1) {
        sps_read_bits(&r, 1);
        sps_read_se(&r);
        sps_read_se(&r);
        uint32_t nref = sps_read_ue(&r);
        for (uint32_t i = 0; i < nref && i < 256; i++) sps_read_se(&r);
    }

    sps_read_ue(&r);      /* max_num_ref_frames */
    sps_read_bits(&r, 1); /* gaps_in_frame_num_value_allowed_flag */
    uint32_t mb_w = sps_read_ue(&r) + 1;
    uint32_t mb_h = sps_read_ue(&r) + 1;
    uint32_t frame_mbs_only = sps_read_bits(&r, 1);
    if (!frame_mbs_only) sps_read_bits(&r, 1);
    sps_read_bits(&r, 1); /* direct_8x8_inference_flag */

    uint32_t crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    if (sps_read_bits(&r, 1)) {
        crop_l = sps_read_ue(&r);
        crop_r = sps_read_ue(&r);
        crop_t = sps_read_ue(&r);
        crop_b = sps_read_ue(&r);
    }

    uint32_t w = mb_w * 16;
    uint32_t h = (2 - frame_mbs_only) * mb_h * 16;
    uint32_t crop_ux = (chroma_format_idc == 1 || chroma_format_idc == 2) ? 2 : 1;
    uint32_t crop_uy = ((chroma_format_idc == 1) ? 2 : 1) * (2 - frame_mbs_only);
    if ((crop_l + crop_r) * crop_ux < w) w -= (crop_l + crop_r) * crop_ux;
    if ((crop_t + crop_b) * crop_uy < h) h -= (crop_t + crop_b) * crop_uy;

    if (w >= 16 && w <= 8192 && h >= 16 && h <= 8192) {
        *out_w = w;
        *out_h = h;
    }
}

/* --- Minimal EBML / Matroska Writers --- */
static size_t ebml_put_id(uint8_t *out, uint32_t id) {
    size_t n = 0;
    if (id > 0xFFFFFF) out[n++] = (uint8_t)(id >> 24);
    if (id > 0xFFFF)   out[n++] = (uint8_t)(id >> 16);
    if (id > 0xFF)     out[n++] = (uint8_t)(id >> 8);
    out[n++] = (uint8_t)(id & 0xFF);
    return n;
}

static size_t ebml_put_vint(uint8_t *out, uint64_t val) {
    if (val < 0x7F) {
        out[0] = (uint8_t)(0x80 | val);
        return 1;
    } else if (val < 0x3FFF) {
        out[0] = (uint8_t)(0x40 | (val >> 8));
        out[1] = (uint8_t)(val & 0xFF);
        return 2;
    } else if (val < 0x1FFFFF) {
        out[0] = (uint8_t)(0x20 | (val >> 16));
        out[1] = (uint8_t)((val >> 8) & 0xFF);
        out[2] = (uint8_t)(val & 0xFF);
        return 3;
    } else {
        out[0] = (uint8_t)(0x10 | (val >> 24));
        out[1] = (uint8_t)((val >> 16) & 0xFF);
        out[2] = (uint8_t)((val >> 8) & 0xFF);
        out[3] = (uint8_t)(val & 0xFF);
        return 4;
    }
}

static size_t ebml_put_unknown_size(uint8_t *out) {
    out[0] = 0x01;
    memset(out + 1, 0xFF, 7);
    return 8;
}

static size_t ebml_put_uint(uint8_t *out, uint32_t id, uint64_t val) {
    uint8_t tmp[8];
    size_t vlen = 0;
    uint64_t v = val;
    do {
        tmp[7 - vlen] = (uint8_t)(v & 0xFF);
        v >>= 8;
        vlen++;
    } while (v > 0);
    size_t n = ebml_put_id(out, id);
    n += ebml_put_vint(out + n, vlen);
    memcpy(out + n, tmp + (8 - vlen), vlen);
    return n + vlen;
}

static size_t ebml_put_bytes(uint8_t *out, uint32_t id, const void *data, size_t len) {
    size_t n = ebml_put_id(out, id);
    n += ebml_put_vint(out + n, len);
    memcpy(out + n, data, len);
    return n + len;
}

static size_t ebml_put_str(uint8_t *out, uint32_t id, const char *s) {
    return ebml_put_bytes(out, id, s, strlen(s));
}

/* Build EBML Header + live Segment + Info + Tracks (V_MPEG4/ISO/AVC).
 * sps and pps include their 4-byte Annex-B start codes (00 00 00 01). */
static size_t mkv_build_header(uint8_t *out, const uint8_t *sps, size_t sps_len,
                               const uint8_t *pps, size_t pps_len, int fps) {
    if (sps_len <= 4 || pps_len <= 4) return 0;
    const uint8_t *sps_raw = sps + 4;
    size_t sps_rlen = sps_len - 4;
    const uint8_t *pps_raw = pps + 4;
    size_t pps_rlen = pps_len - 4;

    uint32_t width = 1920, height = 1080;
    sps_parse_dimensions(sps_raw, sps_rlen, &width, &height);

    /* AVCDecoderConfigurationRecord (ISO/IEC 14496-15) */
    uint8_t avcc[2048];
    if (11 + sps_rlen + pps_rlen > sizeof(avcc)) return 0;
    size_t avcc_len = 0;
    avcc[avcc_len++] = 0x01;
    avcc[avcc_len++] = sps_raw[1];
    avcc[avcc_len++] = sps_raw[2];
    avcc[avcc_len++] = sps_raw[3];
    avcc[avcc_len++] = 0xFF; /* 4-byte NAL length prefix */
    avcc[avcc_len++] = 0xE1; /* 1 SPS */
    avcc[avcc_len++] = (uint8_t)((sps_rlen >> 8) & 0xFF);
    avcc[avcc_len++] = (uint8_t)(sps_rlen & 0xFF);
    memcpy(avcc + avcc_len, sps_raw, sps_rlen);
    avcc_len += sps_rlen;
    avcc[avcc_len++] = 0x01; /* 1 PPS */
    avcc[avcc_len++] = (uint8_t)((pps_rlen >> 8) & 0xFF);
    avcc[avcc_len++] = (uint8_t)(pps_rlen & 0xFF);
    memcpy(avcc + avcc_len, pps_raw, pps_rlen);
    avcc_len += pps_rlen;

    size_t n = 0;

    /* 1. EBML Header */
    uint8_t ebml_body[64];
    size_t el = 0;
    el += ebml_put_uint(ebml_body + el, 0x4286, 1); /* EBMLVersion */
    el += ebml_put_uint(ebml_body + el, 0x42F7, 1); /* EBMLReadVersion */
    el += ebml_put_uint(ebml_body + el, 0x42F2, 4); /* EBMLMaxIDLength */
    el += ebml_put_uint(ebml_body + el, 0x42F3, 8); /* EBMLMaxSizeLength */
    el += ebml_put_str(ebml_body + el, 0x4282, "matroska");
    el += ebml_put_uint(ebml_body + el, 0x4287, 4); /* DocTypeVersion */
    el += ebml_put_uint(ebml_body + el, 0x4285, 2); /* DocTypeReadVersion */
    n += ebml_put_bytes(out + n, 0x1A45DFA3, ebml_body, el);

    /* 2. Segment (unknown size for live streaming) */
    n += ebml_put_id(out + n, 0x18538067);
    n += ebml_put_unknown_size(out + n);

    /* 3. Info */
    uint8_t info_body[64];
    size_t il = 0;
    il += ebml_put_uint(info_body + il, 0x2AD7B1, 1000000); /* 1 ms scale */
    il += ebml_put_str(info_body + il, 0x4D80, "tinystreamer");
    il += ebml_put_str(info_body + il, 0x5741, "tinystreamer");
    n += ebml_put_bytes(out + n, 0x1549A966, info_body, il);

    /* 4. Tracks -> TrackEntry -> Video */
    uint8_t video_body[32];
    size_t vl = 0;
    vl += ebml_put_uint(video_body + vl, 0xB0, width);
    vl += ebml_put_uint(video_body + vl, 0xBA, height);

    uint8_t te_body[2304];
    size_t tl = 0;
    tl += ebml_put_uint(te_body + tl, 0xD7, 1);   /* TrackNumber */
    tl += ebml_put_uint(te_body + tl, 0x73C5, 1); /* TrackUID */
    tl += ebml_put_uint(te_body + tl, 0x83, 1);   /* TrackType = video */
    tl += ebml_put_uint(te_body + tl, 0x9C, 0);   /* FlagLacing = 0 */
    if (fps > 0) {
        tl += ebml_put_uint(te_body + tl, 0x23E383, (uint64_t)(1000000000ULL / (uint64_t)fps));
    }
    tl += ebml_put_str(te_body + tl, 0x86, "V_MPEG4/ISO/AVC");
    tl += ebml_put_bytes(te_body + tl, 0x63A2, avcc, avcc_len);
    tl += ebml_put_bytes(te_body + tl, 0xE0, video_body, vl);

    uint8_t tracks_body[2368];
    size_t trl = ebml_put_bytes(tracks_body, 0xAE, te_body, tl);
    n += ebml_put_bytes(out + n, 0x1654AE6B, tracks_body, trl);

    return n;
}

/* Build a new unknown-size Cluster header with Timestamp (ms). */
static size_t mkv_build_cluster(uint8_t *out, uint64_t cluster_ms) {
    size_t n = 0;
    n += ebml_put_id(out + n, 0x1F43B675);
    n += ebml_put_unknown_size(out + n);
    n += ebml_put_uint(out + n, 0xE7, cluster_ms);
    return n;
}

/* Build SimpleBlock header (up to 13 bytes) before AVCC NAL payload.
 * Caller writes [hdr][raw_nal_bytes (without 4-byte Annex-B start code)]. */
static size_t mkv_build_simpleblock_hdr(uint8_t *out, uint32_t raw_nal_len,
                                        int16_t rel_ts_ms, int is_keyframe) {
    size_t block_payload = 4 + 4 + (size_t)raw_nal_len;
    size_t n = 0;
    out[n++] = 0xA3; /* SimpleBlock */
    n += ebml_put_vint(out + n, block_payload);
    out[n++] = 0x81; /* Track 1 (VINT) */
    out[n++] = (uint8_t)((rel_ts_ms >> 8) & 0xFF);
    out[n++] = (uint8_t)(rel_ts_ms & 0xFF);
    out[n++] = is_keyframe ? 0x80 : 0x00;
    out[n++] = (uint8_t)((raw_nal_len >> 24) & 0xFF);
    out[n++] = (uint8_t)((raw_nal_len >> 16) & 0xFF);
    out[n++] = (uint8_t)((raw_nal_len >> 8) & 0xFF);
    out[n++] = (uint8_t)(raw_nal_len & 0xFF);
    return n;
}

/* --- Server-side .mkv Recording Manager --- */
struct MkvRecorder {
    FILE *fp;
    int header_sent;
    int wait_keyframe;
    uint64_t t0_ms;
    uint64_t cluster_ms;
    char dir[256];
    char active_name[128];
};

static int mkv_ends_with_mkv(const char *s) {
    size_t len = strlen(s);
    return len > 4 && strcmp(s + len - 4, ".mkv") == 0;
}

static int mkv_is_safe_name(const char *name) {
    if (!name || !name[0] || name[0] == '.') return 0;
    size_t len = strlen(name);
    if (len < 5 || len >= 120 || !mkv_ends_with_mkv(name)) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (!isalnum(ch) && ch != '_' && ch != '-' && ch != '.') return 0;
        if (ch == '.' && i + 1 < len && name[i + 1] == '.') return 0;
    }
    return 1;
}

static int mkv_rec_open_path(struct MkvRecorder *rec, const char *path, const char *name) {
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        perror("fopen record.mkv");
        return -1;
    }
    setvbuf(fp, NULL, _IOFBF, 65536);
    rec->fp = fp;
    rec->header_sent = 0;
    rec->wait_keyframe = 0;
    rec->t0_ms = 0;
    rec->cluster_ms = 0;
    snprintf(rec->active_name, sizeof(rec->active_name), "%s", name);
    fprintf(stderr, "Recording started: %s\n", path);
    return 0;
}

static void mkv_mkdir_p(const char *dir) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int mkv_rec_init(struct MkvRecorder *rec, const char *arg) {
    memset(rec, 0, sizeof(*rec));
    if (!arg || !arg[0]) {
        snprintf(rec->dir, sizeof(rec->dir), "recordings");
        mkv_mkdir_p(rec->dir);
        return 0;
    }
    if (mkv_ends_with_mkv(arg)) {
        const char *slash = strrchr(arg, '/');
        if (slash && slash > arg) {
            size_t dlen = (size_t)(slash - arg);
            if (dlen >= sizeof(rec->dir)) dlen = sizeof(rec->dir) - 1;
            memcpy(rec->dir, arg, dlen);
            rec->dir[dlen] = '\0';
            mkv_mkdir_p(rec->dir);
            return mkv_rec_open_path(rec, arg, slash + 1);
        } else {
            snprintf(rec->dir, sizeof(rec->dir), ".");
            return mkv_rec_open_path(rec, arg, slash ? slash + 1 : arg);
        }
    }
    snprintf(rec->dir, sizeof(rec->dir), "%s", arg);
    size_t dlen = strlen(rec->dir);
    while (dlen > 1 && rec->dir[dlen - 1] == '/') rec->dir[--dlen] = '\0';
    mkv_mkdir_p(rec->dir);
    return 0;
}

static int mkv_rec_start(struct MkvRecorder *rec) {
    if (rec->fp) return 0;
    mkv_mkdir_p(rec->dir);
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char name[64];
    snprintf(name, sizeof(name), "rec_%04d%02d%02d_%02d%02d%02d.mkv",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    char path[400];
    snprintf(path, sizeof(path), "%s/%s", rec->dir, name);
    return mkv_rec_open_path(rec, path, name);
}

static void mkv_rec_stop(struct MkvRecorder *rec) {
    if (!rec->fp) return;
    fflush(rec->fp);
    fclose(rec->fp);
    rec->fp = NULL;
    fprintf(stderr, "Recording stopped: %s\n", rec->active_name);
    rec->active_name[0] = '\0';
    rec->header_sent = 0;
    rec->wait_keyframe = 0;
    rec->t0_ms = 0;
    rec->cluster_ms = 0;
}

struct MkvFileEntry {
    char name[128];
    uint64_t size;
    time_t mtime;
};

static int mkv_entry_cmp(const void *a, const void *b) {
    const struct MkvFileEntry *ea = (const struct MkvFileEntry *)a;
    const struct MkvFileEntry *eb = (const struct MkvFileEntry *)b;
    if (eb->mtime != ea->mtime) return (eb->mtime > ea->mtime) ? 1 : -1;
    return strcmp(eb->name, ea->name);
}

static size_t mkv_list_json(struct MkvRecorder *rec, char *out, size_t out_sz) {
    if (rec->fp) fflush(rec->fp);
    struct MkvFileEntry entries[128];
    size_t count = 0;

    DIR *d = opendir(rec->dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && count < 128) {
            if (!mkv_is_safe_name(de->d_name)) continue;
            char path[400];
            snprintf(path, sizeof(path), "%s/%s", rec->dir, de->d_name);
            struct stat st;
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                snprintf(entries[count].name, sizeof(entries[count].name), "%s", de->d_name);
                entries[count].size = (uint64_t)st.st_size;
                entries[count].mtime = st.st_mtime;
                count++;
            }
        }
        closedir(d);
    }
    if (count > 1) qsort(entries, count, sizeof(entries[0]), mkv_entry_cmp);

    size_t n = 0;
    int r = snprintf(out + n, out_sz - n,
                     "{\"recording\":%s,\"active\":\"%s\",\"files\":[",
                     rec->fp ? "true" : "false",
                     rec->fp ? rec->active_name : "");
    if (r < 0 || (size_t)r >= out_sz - n) return 0;
    n += (size_t)r;

    for (size_t i = 0; i < count; i++) {
        r = snprintf(out + n, out_sz - n, "%s{\"name\":\"%s\",\"size\":%llu}",
                     i ? "," : "", entries[i].name,
                     (unsigned long long)entries[i].size);
        if (r < 0 || (size_t)r + 4 >= out_sz - n) break;
        n += (size_t)r;
    }
    r = snprintf(out + n, out_sz - n, "]}");
    if (r > 0 && (size_t)r < out_sz - n) n += (size_t)r;
    return n;
}

#endif /* MKV_MUX_H */
