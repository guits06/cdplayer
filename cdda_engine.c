#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <linux/cdrom.h>
#include <alsa/asoundlib.h>
#include <glob.h>
#include <limits.h>
#include <sched.h>

#include "cdda_engine.h"
#include "native/common/dsp_kernels.h"

// Ring Buffer: 7500 sectors * 2352 bytes = 17,640,000 bytes (~100 seconds of audio)
#define RING_BUF_BYTES (RING_BUFFER_SECTORS * CD_FRAME_SIZE)
#define RIP_RING_BYTES (RIP_RING_SECTORS * CD_FRAME_SIZE)
#define READ_BATCH_SECTORS 16 // Read 16 sectors (~37.6 KB) per batch
#define READ_BATCH_BYTES (READ_BATCH_SECTORS * CD_FRAME_SIZE)

typedef struct {
    uint8_t data[RING_BUF_BYTES];
    size_t write_pos;
    size_t read_pos;
    size_t count;
    bool eof;
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
} RingBuffer;

// Leaf-locked single-pass rip tee ring buffer (~4.6 MiB, ~27.3 s of audio)
typedef struct {
    uint8_t data[RIP_RING_BYTES];
    size_t write_pos;
    size_t read_pos;
    size_t count;
    bool active;
    bool eof;
    int error_code; // 0 = ok, -1 = optical/unreadable sector, -2 = stopped/ejected/DAC error
    char error_msg[256];
    pthread_mutex_t mutex;
    pthread_cond_t not_empty; // initialized with CLOCK_MONOTONIC
    pthread_cond_t not_full;
} RipRingBuffer;

typedef struct {
    char device_path[256];
    int speed_x;
    int cd_fd;
    CDDiscInfo disc_info;
    bool initialized;
    
    // Playback state
    int state; // 0: idle, 1: playing, 2: paused, 3: starting, -1: error, -3: dac error
    int session_id;
    int current_track;
    int playback_initial_lba;
    uint64_t frames_played; // Audio frames written to ALSA (1 frame = 4 bytes)
    double duration_sec;
    char error_msg[256];
    char alsa_device[64];
    snd_pcm_t* active_pcm;

    // Reader state for gapless Red Book playback
    int reader_track;
    int current_read_lba;
    int reader_end_lba;

    // Channel volume and balance
    int vol_l;    // 0 - 100, default 100
    int vol_r;    // 0 - 100, default 100
    bool mute_l;  // default false
    bool mute_r;  // default false

    // Threading
    pthread_t reader_thread;
    pthread_t player_thread;
    bool threads_running;
    volatile bool stop_requested;
    volatile bool pause_requested;
    pthread_mutex_t state_mutex;
    pthread_mutex_t lifecycle_mutex;
    pthread_mutex_t io_mutex;

    RingBuffer ring;
    RipRingBuffer rip_ring;
} EngineState;

static EngineState g_engine = {0};

// --- RING BUFFER IMPLEMENTATION ---

static void ring_init(RingBuffer* rb) {
    rb->write_pos = 0;
    rb->read_pos = 0;
    rb->count = 0;
    rb->eof = false;
    pthread_mutex_init(&rb->mutex, NULL);
    pthread_cond_init(&rb->not_empty, NULL);
    pthread_cond_init(&rb->not_full, NULL);
}

static void ring_reset(RingBuffer* rb) {
    pthread_mutex_lock(&rb->mutex);
    rb->write_pos = 0;
    rb->read_pos = 0;
    rb->count = 0;
    rb->eof = false;
    pthread_cond_broadcast(&rb->not_full);
    pthread_mutex_unlock(&rb->mutex);
}

static void ring_set_eof(RingBuffer* rb) {
    pthread_mutex_lock(&rb->mutex);
    rb->eof = true;
    pthread_cond_broadcast(&rb->not_empty);
    pthread_mutex_unlock(&rb->mutex);
}

static size_t ring_write(RingBuffer* rb, const uint8_t* src, size_t bytes, volatile bool* stop_flag) {
    size_t written = 0;
    while (written < bytes) {
        pthread_mutex_lock(&rb->mutex);
        while (rb->count >= RING_BUF_BYTES && !(*stop_flag)) {
            pthread_cond_wait(&rb->not_full, &rb->mutex);
        }
        if (*stop_flag) {
            pthread_mutex_unlock(&rb->mutex);
            break;
        }

        size_t available = RING_BUF_BYTES - rb->count;
        size_t to_write = bytes - written;
        if (to_write > available) to_write = available;

        size_t part1 = RING_BUF_BYTES - rb->write_pos;
        if (part1 > to_write) part1 = to_write;
        size_t part2 = to_write - part1;

        memcpy(rb->data + rb->write_pos, src + written, part1);
        if (part2 > 0) {
            memcpy(rb->data, src + written + part1, part2);
        }

        rb->write_pos = (rb->write_pos + to_write) % RING_BUF_BYTES;
        rb->count += to_write;
        written += to_write;

        pthread_cond_signal(&rb->not_empty);
        pthread_mutex_unlock(&rb->mutex);
    }
    return written;
}

static size_t ring_read(RingBuffer* rb, uint8_t* dst, size_t bytes, volatile bool* stop_flag) {
    size_t bytes_read = 0;
    while (bytes_read < bytes) {
        pthread_mutex_lock(&rb->mutex);
        while (rb->count == 0 && !(*stop_flag) && !rb->eof) {
            pthread_cond_wait(&rb->not_empty, &rb->mutex);
        }
        if (rb->count == 0 && (*stop_flag || rb->eof)) {
            pthread_mutex_unlock(&rb->mutex);
            break;
        }

        size_t available = rb->count;
        size_t to_read = bytes - bytes_read;
        if (to_read > available) to_read = available;

        size_t part1 = RING_BUF_BYTES - rb->read_pos;
        if (part1 > to_read) part1 = to_read;
        size_t part2 = to_read - part1;

        memcpy(dst + bytes_read, rb->data + rb->read_pos, part1);
        if (part2 > 0) {
            memcpy(dst + bytes_read + part1, rb->data, part2);
        }

        rb->read_pos = (rb->read_pos + to_read) % RING_BUF_BYTES;
        rb->count -= to_read;
        bytes_read += to_read;

        pthread_cond_signal(&rb->not_full);
        pthread_mutex_unlock(&rb->mutex);
    }
    return bytes_read;
}

static int ring_fill_percentage(RingBuffer* rb) {
    pthread_mutex_lock(&rb->mutex);
    int pct = (int)((rb->count * 100ULL) / RING_BUF_BYTES);
    pthread_mutex_unlock(&rb->mutex);
    return pct;
}

// --- SINGLE-PASS RIP TEE RING BUFFER (leaf lock: never acquires other mutexes) ---

static void rip_ring_init(RipRingBuffer* rb) {
    rb->write_pos = 0;
    rb->read_pos = 0;
    rb->count = 0;
    rb->active = false;
    rb->eof = false;
    rb->error_code = 0;
    rb->error_msg[0] = '\0';
    pthread_mutex_init(&rb->mutex, NULL);
    pthread_cond_init(&rb->not_full, NULL);

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&rb->not_empty, &cattr);
    pthread_condattr_destroy(&cattr);
}

static void rip_ring_destroy(RipRingBuffer* rb) {
    pthread_mutex_destroy(&rb->mutex);
    pthread_cond_destroy(&rb->not_empty);
    pthread_cond_destroy(&rb->not_full);
}

static void rip_ring_reset(RipRingBuffer* rb, bool enable) {
    pthread_mutex_lock(&rb->mutex);
    rb->write_pos = 0;
    rb->read_pos = 0;
    rb->count = 0;
    rb->eof = false;
    rb->error_code = 0;
    rb->error_msg[0] = '\0';
    rb->active = enable;
    pthread_cond_broadcast(&rb->not_full);
    pthread_cond_broadcast(&rb->not_empty);
    pthread_mutex_unlock(&rb->mutex);
}

static bool rip_ring_is_active(RipRingBuffer* rb) {
    pthread_mutex_lock(&rb->mutex);
    bool act = rb->active;
    pthread_mutex_unlock(&rb->mutex);
    return act;
}

static void rip_ring_set_eof(RipRingBuffer* rb) {
    pthread_mutex_lock(&rb->mutex);
    if (rb->active) {
        rb->eof = true;
        rb->active = false;
        pthread_cond_broadcast(&rb->not_empty);
    }
    pthread_mutex_unlock(&rb->mutex);
}

static void rip_ring_set_error(RipRingBuffer* rb, int code, const char* msg) {
    pthread_mutex_lock(&rb->mutex);
    if ((rb->active || rb->count > 0) && !rb->eof && rb->error_code == 0) {
        rb->error_code = code;
        snprintf(rb->error_msg, sizeof(rb->error_msg), "%s", msg ? msg : "Error de ripeo");
        rb->active = false;
        pthread_cond_broadcast(&rb->not_empty);
        pthread_cond_broadcast(&rb->not_full);
    }
    pthread_mutex_unlock(&rb->mutex);
}

static void rip_ring_write(RipRingBuffer* rb, const uint8_t* src, size_t bytes, volatile bool* stop_flag) {
    size_t written = 0;
    while (written < bytes) {
        pthread_mutex_lock(&rb->mutex);
        while (rb->count >= RIP_RING_BYTES && rb->active && !(*stop_flag)) {
            pthread_cond_wait(&rb->not_full, &rb->mutex);
        }
        if (!rb->active || *stop_flag) {
            pthread_mutex_unlock(&rb->mutex);
            break;
        }

        size_t available = RIP_RING_BYTES - rb->count;
        size_t to_write = bytes - written;
        if (to_write > available) to_write = available;

        size_t part1 = RIP_RING_BYTES - rb->write_pos;
        if (part1 > to_write) part1 = to_write;
        size_t part2 = to_write - part1;

        memcpy(rb->data + rb->write_pos, src + written, part1);
        if (part2 > 0) {
            memcpy(rb->data, src + written + part1, part2);
        }

        rb->write_pos = (rb->write_pos + to_write) % RIP_RING_BYTES;
        rb->count += to_write;
        written += to_write;

        pthread_cond_signal(&rb->not_empty);
        pthread_mutex_unlock(&rb->mutex);
    }
}

// --- HARDWARE SPEED & LOW-LEVEL ACCESS ---

static int set_hardware_speed(int fd, int speed) {
    if (fd < 0) return -1;
    if (speed <= 0) speed = 2;
    // Always keep manual tray door unlocked so hardware eject button works
    ioctl(fd, CDROM_LOCKDOOR, 0);
    // Standard Linux CD-ROM ioctl (do NOT send SCSI 0xB6 SET STREAMING: wedges Initio 13fd:0840 USB-SATA bridge)
    return ioctl(fd, CDROM_SELECT_SPEED, speed);
}

static bool is_disc_removed_fd(int fd) {
    if (fd < 0) return true;
    // Require 5 consecutive confirmations 80ms apart to eliminate transient USB-SATA bridge glitches
    for (int retry = 0; retry < 5; retry++) {
        pthread_mutex_lock(&g_engine.io_mutex);
        int st = ioctl(fd, CDROM_DRIVE_STATUS, 0);
        int err = errno;
        pthread_mutex_unlock(&g_engine.io_mutex);

        if (st == CDS_DRIVE_NOT_READY) {
            return false; // Drive is spinning up or busy
        }

        bool removed = (st == CDS_NO_DISC || st == CDS_TRAY_OPEN ||
                        (st < 0 && (err == ENODEV || err == ENOMEDIUM || err == EBADF)));
        if (!removed) {
            return false; // Disc is present or drive is busy/ready
        }
        if (retry < 4) {
            usleep(80000); // 80ms debounce delay
        }
    }
    return true; // Confirmed removed 5 consecutive times
}

// Read raw CDDA sectors via Linux ioctl CDROMREADAUDIO or SCSI MMC-3 fallback (caller holds io_mutex)
static int read_cdda_sectors_unlocked(int fd, int start_lba, int nframes, uint8_t* out_buffer) {
    struct cdrom_read_audio ra;
    ra.addr.lba = start_lba;
    ra.addr_format = CDROM_LBA;
    ra.nframes = nframes;
    ra.buf = out_buffer;

    int ret = ioctl(fd, CDROMREADAUDIO, &ra);
    if (ret == 0) {
        return nframes;
    }

    // Fallback: SCSI MMC-3 READ CD (0xBE) command via CDROM_SEND_PACKET
    struct cdrom_generic_command cgc;
    memset(&cgc, 0, sizeof(cgc));
    cgc.cmd[0] = 0xBE; // READ CD
    cgc.cmd[1] = 0x04; // Expected sector type = CD-DA
    cgc.cmd[2] = (start_lba >> 24) & 0xFF;
    cgc.cmd[3] = (start_lba >> 16) & 0xFF;
    cgc.cmd[4] = (start_lba >> 8) & 0xFF;
    cgc.cmd[5] = start_lba & 0xFF;
    cgc.cmd[6] = (nframes >> 16) & 0xFF;
    cgc.cmd[7] = (nframes >> 8) & 0xFF;
    cgc.cmd[8] = nframes & 0xFF;
    cgc.cmd[9] = 0x10; // User data only (2352 bytes/sector)
    cgc.buffer = out_buffer;
    cgc.buflen = nframes * CD_FRAME_SIZE;
    cgc.data_direction = CGC_DATA_READ;
    cgc.quiet = 1;
    cgc.timeout = 3000;

    ret = ioctl(fd, CDROM_SEND_PACKET, &cgc);
    return (ret == 0) ? nframes : -1;
}

static int read_cdda_sectors(int fd, int start_lba, int nframes, uint8_t* out_buffer) {
    pthread_mutex_lock(&g_engine.io_mutex);
    int ret = read_cdda_sectors_unlocked(fd, start_lba, nframes, out_buffer);
    pthread_mutex_unlock(&g_engine.io_mutex);
    return ret;
}

// Read CD-TEXT directly from Lead-In via SCSI MMC READ TOC/PMA/ATIP (Format 0x05)
static void read_cdtext_fd(int fd, CDDiscInfo* out_info) {
    if (fd < 0 || !out_info) return;
    uint8_t buf[4096];
    memset(buf, 0, sizeof(buf));

    struct cdrom_generic_command cgc;
    memset(&cgc, 0, sizeof(cgc));
    cgc.cmd[0] = 0x43; // GPCMD_READ_TOC_PMA_ATIP
    cgc.cmd[2] = 0x05; // Format 5: CD-TEXT
    cgc.cmd[7] = (sizeof(buf) >> 8) & 0xFF;
    cgc.cmd[8] = sizeof(buf) & 0xFF;
    cgc.buffer = buf;
    cgc.buflen = sizeof(buf);
    cgc.data_direction = CGC_DATA_READ;
    cgc.quiet = 1;
    cgc.timeout = 1500;

    if (ioctl(fd, CDROM_SEND_PACKET, &cgc) != 0) {
        return;
    }

    int data_len = ((int)buf[0] << 8) | (int)buf[1];
    if (data_len < 20) return;

    size_t total_bytes = (size_t)data_len + 2;
    if (total_bytes > sizeof(buf)) total_bytes = sizeof(buf);

    char accum_title[256] = {0};
    size_t accum_title_len = 0;
    int cur_title_trk = -1;

    char accum_artist[256] = {0};
    size_t accum_artist_len = 0;
    int cur_artist_trk = -1;

    for (size_t offset = 4; offset + 18 <= total_bytes; offset += 18) {
        const uint8_t* pack = buf + offset;
        uint8_t pack_type = pack[0];
        if (pack_type != 0x80 && pack_type != 0x81) continue;
        if (pack[1] & 0x80) continue; // Skip extension packs
        if (pack[3] & 0x80) continue; // Skip DBCS 16-bit packs

        int pack_trk = pack[1] & 0x7F;
        char* accum = (pack_type == 0x80) ? accum_title : accum_artist;
        size_t* accum_len = (pack_type == 0x80) ? &accum_title_len : &accum_artist_len;
        int* cur_trk = (pack_type == 0x80) ? &cur_title_trk : &cur_artist_trk;

        if (*cur_trk < 0 || (*accum_len == 0 && (pack[3] & 0x0F) == 0)) {
            *cur_trk = pack_trk;
        }

        for (int j = 4; j < 16; j++) {
            char c = (char)pack[j];
            if (c != '\0') {
                if (*accum_len + 1 < 255) {
                    accum[(*accum_len)++] = c;
                    accum[*accum_len] = '\0';
                }
            } else {
                if (*accum_len > 0 && accum[0] != '\t') {
                    int t = *cur_trk;
                    if (t == 0) {
                        if (pack_type == 0x80) {
                            snprintf(out_info->album_title, sizeof(out_info->album_title), "%.127s", accum);
                        } else {
                            snprintf(out_info->album_artist, sizeof(out_info->album_artist), "%.127s", accum);
                        }
                    } else if (t >= out_info->first_track && t <= out_info->last_track) {
                        int idx = t - out_info->first_track;
                        if (idx >= 0 && idx < out_info->track_count) {
                            if (pack_type == 0x80) {
                                snprintf(out_info->tracks[idx].title, sizeof(out_info->tracks[idx].title), "%.127s", accum);
                            } else {
                                snprintf(out_info->tracks[idx].artist, sizeof(out_info->tracks[idx].artist), "%.127s", accum);
                            }
                        }
                    }
                }
                *accum_len = 0;
                accum[0] = '\0';
                if (*cur_trk >= 0) {
                    (*cur_trk)++;
                }
            }
        }
    }
}

// Read CD Table of Contents (TOC) directly from open file descriptor
static int read_disc_info_fd(int fd, CDDiscInfo* out_info) {
    if (fd < 0 || !out_info) return -1;
    memset(out_info, 0, sizeof(CDDiscInfo));

    struct cdrom_tochdr th;
    if (ioctl(fd, CDROMREADTOCHDR, &th) < 0) {
        return -2;
    }

    int raw_count = th.cdth_trk1 - th.cdth_trk0 + 1;
    if (raw_count <= 0) return 0;
    if (raw_count > MAX_TRACKS) raw_count = MAX_TRACKS;

    int audio_count = 0;
    int first_trailing_data_lba = -1;

    for (int i = 0; i < raw_count; i++) {
        int trk_num = th.cdth_trk0 + i;
        struct cdrom_tocentry te;
        memset(&te, 0, sizeof(te));
        te.cdte_track = trk_num;
        te.cdte_format = CDROM_LBA;

        if (ioctl(fd, CDROMREADTOCENTRY, &te) == 0) {
            if (te.cdte_ctrl & CDROM_DATA_TRACK) {
                if (audio_count > 0 && first_trailing_data_lba < 0) {
                    first_trailing_data_lba = te.cdte_addr.lba;
                    break;
                }
                continue; // Skip leading data track (Mixed-Mode CD)
            }

            if (audio_count == 0) {
                out_info->first_track = trk_num;
            } else if (trk_num != out_info->first_track + audio_count) {
                break; // Enforce contiguous audio track numbering
            }

            out_info->tracks[audio_count].track_num = trk_num;
            out_info->tracks[audio_count].start_lba = te.cdte_addr.lba;
            snprintf(out_info->tracks[audio_count].title,
                     sizeof(out_info->tracks[audio_count].title),
                     "Pista %d", trk_num);
            out_info->last_track = trk_num;
            audio_count++;
        }
    }

    out_info->track_count = audio_count;
    if (audio_count == 0) {
        return 0;
    }

    if (first_trailing_data_lba > 0) {
        struct cdrom_multisession ms;
        memset(&ms, 0, sizeof(ms));
        ms.addr_format = CDROM_LBA;
        if (ioctl(fd, CDROMMULTISESSION, &ms) == 0 &&
            ms.xa_flag != 0 &&
            ms.addr.lba == first_trailing_data_lba &&
            first_trailing_data_lba > 11400) {
            // Enhanced CD (CD-Extra) Blue Book gap: 150s (11400 sectors) lead-out + lead-in before session 2
            out_info->leadout_lba = first_trailing_data_lba - 11400;
        } else {
            out_info->leadout_lba = first_trailing_data_lba;
        }
    } else {
        struct cdrom_tocentry te_leadout;
        memset(&te_leadout, 0, sizeof(te_leadout));
        te_leadout.cdte_track = CDROM_LEADOUT;
        te_leadout.cdte_format = CDROM_LBA;

        if (ioctl(fd, CDROMREADTOCENTRY, &te_leadout) == 0) {
            out_info->leadout_lba = te_leadout.cdte_addr.lba;
        } else {
            out_info->leadout_lba = out_info->tracks[audio_count - 1].start_lba + 15000;
        }
    }

    for (int i = 0; i < audio_count; i++) {
        int next_lba = (i + 1 < audio_count) ? out_info->tracks[i + 1].start_lba : out_info->leadout_lba;
        int sectors = next_lba - out_info->tracks[i].start_lba;
        if (sectors < 75) sectors = 75;
        out_info->tracks[i].total_sectors = sectors;
        out_info->tracks[i].duration_sec = sectors / CD_FRAMES_PER_SEC;
    }

    // Read native CD-TEXT from Lead-In if present (< 10ms)
    read_cdtext_fd(fd, out_info);

    return audio_count;
}

// Helper to open the CD device with automatic dynamic discovery across nodes
static int open_cd_device_with_fallback(const char* preferred_path) {
    char candidates[16][256];
    int n_candidates = 0;

    #define ADD_CANDIDATE(p) do { \
        const char* _p = (p); \
        if (_p && _p[0] && access(_p, F_OK) == 0) { \
            char resolved[PATH_MAX]; \
            const char* actual = realpath(_p, resolved) ? resolved : _p; \
            bool dup = false; \
            for (int k = 0; k < n_candidates; k++) { \
                if (strcmp(candidates[k], actual) == 0) { dup = true; break; } \
            } \
            if (!dup && n_candidates < 16) { \
                snprintf(candidates[n_candidates++], sizeof(candidates[0]), "%.255s", actual); \
            } \
        } \
    } while(0)

    if (preferred_path && preferred_path[0]) ADD_CANDIDATE(preferred_path);
    if (g_engine.device_path[0]) ADD_CANDIDATE(g_engine.device_path);

    glob_t g;
    if (glob("/dev/disk/by-id/usb-*DVD*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) ADD_CANDIDATE(g.gl_pathv[i]);
        globfree(&g);
    }
    if (glob("/dev/disk/by-id/usb-*CD*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) ADD_CANDIDATE(g.gl_pathv[i]);
        globfree(&g);
    }

    ADD_CANDIDATE("/dev/sr0");
    ADD_CANDIDATE("/dev/sr1");
    ADD_CANDIDATE("/dev/sr2");
    ADD_CANDIDATE("/dev/sr3");
    ADD_CANDIDATE("/dev/cdrom");

    for (int retry = 0; retry < 40; retry++) {
        bool any_spinning_up = false;
        for (int i = 0; i < n_candidates; i++) {
            int fd = open(candidates[i], O_RDONLY | O_NONBLOCK);
            if (fd >= 0) {
                ioctl(fd, CDROM_LOCKDOOR, 0);
                int drv_status = ioctl(fd, CDROM_DRIVE_STATUS, 0);
                if (drv_status == CDS_NO_DISC || drv_status == CDS_TRAY_OPEN) {
                    close(fd);
                    continue;
                }
                struct cdrom_tochdr th;
                if (ioctl(fd, CDROMREADTOCHDR, &th) == 0) {
                    snprintf(g_engine.device_path, sizeof(g_engine.device_path), "%.255s", candidates[i]);
                    return fd;
                }
                any_spinning_up = true;
                close(fd);
            }
        }
        if (!any_spinning_up) {
            errno = ENOMEDIUM;
            break;
        }
        usleep(100000); // 100ms
    }

    return -1;
}

// --- METADATA ENRICHMENT API ---

int cdda_set_track_title(int track, const char* title) {
    pthread_mutex_lock(&g_engine.state_mutex);
    if (track >= g_engine.disc_info.first_track && track <= g_engine.disc_info.last_track) {
        int idx = track - g_engine.disc_info.first_track;
        snprintf(g_engine.disc_info.tracks[idx].title, sizeof(g_engine.disc_info.tracks[idx].title), "%s", title);
    }
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

// --- WORKER THREADS ---

static void* reader_thread_func(void* arg) {
    (void)arg;
    uint8_t batch_buf[READ_BATCH_BYTES];
    int fd = g_engine.cd_fd;
    int consecutive_sector_failures = 0;
    bool refill_hold = false;

    while (!g_engine.stop_requested) {
        // Gapless track boundary check
        if (g_engine.current_read_lba >= g_engine.reader_end_lba) {
            int next_track_num = g_engine.reader_track + 1;
            int next_idx = next_track_num - g_engine.disc_info.first_track;

            if (next_idx < g_engine.disc_info.track_count && next_track_num <= g_engine.disc_info.last_track) {
                // Continuous Red Book audio stream: seamlessly transition to next track
                CDTrack* next_trk = &g_engine.disc_info.tracks[next_idx];
                g_engine.reader_track = next_track_num;
                g_engine.current_read_lba = next_trk->start_lba;
                g_engine.reader_end_lba = next_trk->start_lba + next_trk->total_sectors;
            } else {
                // Last track completed: signal EOF to playback and rip ring buffers
                ring_set_eof(&g_engine.ring);
                rip_ring_set_eof(&g_engine.rip_ring);
                break;
            }
        }

        int fill_pct = ring_fill_percentage(&g_engine.ring);

        // While paused and >=10% (~10s) is buffered, stay completely idle so the drive spins down
        if (g_engine.pause_requested && fill_pct >= 10) {
            usleep(100000); // 100ms
            continue;
        }

        // Refill hysteresis: fill to 85% (~85s), then stop issuing SCSI reads until
        // buffer drains to 20% (~20s left) so the drive firmware naturally spins down (~65s quiet per cycle)
        if (fill_pct >= 85) {
            refill_hold = true;
        } else if (fill_pct <= 20) {
            refill_hold = false;
        }
        if (refill_hold) {
            usleep(100000); // 100ms
            continue;
        }

        int remaining = g_engine.reader_end_lba - g_engine.current_read_lba;
        int to_read = (remaining > READ_BATCH_SECTORS) ? READ_BATCH_SECTORS : remaining;
        if (to_read <= 0) to_read = READ_BATCH_SECTORS;

        int sectors_read = read_cdda_sectors(fd, g_engine.current_read_lba, to_read, batch_buf);
        if (sectors_read <= 0) {
            int read_errno = errno;
            bool rip_on = rip_ring_is_active(&g_engine.rip_ring);

            // Wait if drive is spinning up / transitioning (CDS_DRIVE_NOT_READY)
            for (int w = 0; w < 20 && !g_engine.stop_requested; w++) {
                pthread_mutex_lock(&g_engine.io_mutex);
                int drv_st = ioctl(fd, CDROM_DRIVE_STATUS, 0);
                pthread_mutex_unlock(&g_engine.io_mutex);
                if (drv_st != CDS_DRIVE_NOT_READY) {
                    break;
                }
                usleep(100000); // 100ms slice (up to 2s max)
            }

            // Fallback to single-sector retry for scratched/damaged sectors
            bool recovered = false;
            int max_retries = rip_on ? 8 : 6;
            for (int r = 0; r < max_retries && !g_engine.stop_requested; r++) {
                usleep(80000);
                sectors_read = read_cdda_sectors(fd, g_engine.current_read_lba, 1, batch_buf);
                if (sectors_read > 0) {
                    recovered = true;
                    break;
                }
                read_errno = errno;
            }

            if (!recovered) {
                fprintf(stderr, "[cdda_engine] Read failed at LBA %d (errno=%d: %s), checking drive status...\n",
                        g_engine.current_read_lba, read_errno, strerror(read_errno));
                fflush(stderr);

                pthread_mutex_lock(&g_engine.io_mutex);
                int st = ioctl(fd, CDROM_DRIVE_STATUS, 0);
                int err = errno;
                pthread_mutex_unlock(&g_engine.io_mutex);

                if (is_disc_removed_fd(fd)) {
                    if (st < 0 && (err == ENODEV || err == EIO || err == EBADF)) {
                        pthread_mutex_lock(&g_engine.state_mutex);
                        char dev_copy[256];
                        snprintf(dev_copy, sizeof(dev_copy), "%s", g_engine.device_path);
                        int new_fd = open_cd_device_with_fallback(dev_copy);
                        if (new_fd >= 0) {
                            pthread_mutex_lock(&g_engine.io_mutex);
                            close(fd);
                            fd = new_fd;
                            g_engine.cd_fd = new_fd;
                            set_hardware_speed(fd, g_engine.speed_x);
                            pthread_mutex_unlock(&g_engine.io_mutex);
                            pthread_mutex_unlock(&g_engine.state_mutex);
                            fprintf(stderr, "[cdda_engine] Reopened CD device successfully after transient error (errno=%d)\n", err);
                            fflush(stderr);
                            continue;
                        }
                        pthread_mutex_unlock(&g_engine.state_mutex);
                    }

                    fprintf(stderr, "[cdda_engine] Disc confirmed removed (status=%d, errno=%d)\n", st, err);
                    fflush(stderr);

                    rip_ring_set_error(&g_engine.rip_ring, -2, "Disco expulsado");
                    pthread_mutex_lock(&g_engine.state_mutex);
                    snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "Disco expulsado");
                    g_engine.state = -2;
                    pthread_mutex_unlock(&g_engine.state_mutex);
                    pthread_mutex_lock(&g_engine.ring.mutex);
                    g_engine.stop_requested = true;
                    g_engine.ring.eof = true;
                    pthread_cond_broadcast(&g_engine.ring.not_empty);
                    pthread_mutex_unlock(&g_engine.ring.mutex);
                    break;
                }
                if (rip_on) {
                    // Never conceal failed sectors with zeros into a bit-perfect FLAC rip
                    char rip_err[256];
                    snprintf(rip_err, sizeof(rip_err), "Sector ilegible en LBA %d", g_engine.current_read_lba);
                    rip_ring_set_error(&g_engine.rip_ring, -1, rip_err);
                }
                consecutive_sector_failures++;
                if (consecutive_sector_failures > 75) { // > 1 second of completely unreadable disc
                    rip_ring_set_error(&g_engine.rip_ring, -1, "Error de lectura óptica");
                    pthread_mutex_lock(&g_engine.state_mutex);
                    snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "Error de lectura óptica en sector %d", g_engine.current_read_lba);
                    g_engine.state = -1;
                    pthread_mutex_unlock(&g_engine.state_mutex);
                    ring_set_eof(&g_engine.ring);
                    break;
                }
                // Conceal single damaged sector (13.3ms) with silence so playback never hangs
                memset(batch_buf, 0, CD_FRAME_SIZE);
                sectors_read = 1;
            } else {
                consecutive_sector_failures = 0;
            }
        } else {
            consecutive_sector_failures = 0;
        }

        size_t bytes = (size_t)sectors_read * CD_FRAME_SIZE;
        ring_write(&g_engine.ring, batch_buf, bytes, &g_engine.stop_requested);
        if (!g_engine.stop_requested && rip_ring_is_active(&g_engine.rip_ring)) {
            rip_ring_write(&g_engine.rip_ring, batch_buf, bytes, &g_engine.stop_requested);
        }

        g_engine.current_read_lba += sectors_read;
    }

    return NULL;
}

static int open_and_configure_cdda_pcm(
    const char* dev_name,
    snd_pcm_t** out_pcm,
    bool* out_need_s32,
    int* out_err
) {
    snd_pcm_t* pcm = NULL;
    int err = snd_pcm_open(&pcm, dev_name, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        *out_err = err;
        return err;
    }

    bool need_s32 = false;
    snd_pcm_hw_params_t* hw_params;
    snd_pcm_hw_params_alloca(&hw_params);
    snd_pcm_hw_params_any(pcm, hw_params);
    (void)snd_pcm_hw_params_set_rate_resample(pcm, hw_params, 0);
    snd_pcm_hw_params_set_access(pcm, hw_params, SND_PCM_ACCESS_RW_INTERLEAVED);

    // Try native S16_LE first (Red Book CD standard: 16-bit 44.1 kHz stereo)
    if (snd_pcm_hw_params_set_format(pcm, hw_params, SND_PCM_FORMAT_S16_LE) < 0) {
        // Fallback: S32_LE (supported by high-end DACs like SMSL SU-1)
        if (snd_pcm_hw_params_set_format(pcm, hw_params, SND_PCM_FORMAT_S32_LE) < 0) {
            snd_pcm_close(pcm);
            *out_err = -EINVAL;
            return -EINVAL;
        }
        need_s32 = true;
    }

    snd_pcm_hw_params_set_channels(pcm, hw_params, 2);
    unsigned int rate = 44100;
    if ((err = snd_pcm_hw_params_set_rate_near(pcm, hw_params, &rate, 0)) < 0 || rate != 44100) {
        snd_pcm_close(pcm);
        *out_err = (err < 0) ? err : -EINVAL;
        return *out_err;
    }

    // Buffer parameters: 2048 frames period (~46ms), 16384 frames buffer (~370ms)
    snd_pcm_uframes_t buffer_frames = 16384;
    snd_pcm_uframes_t period_frames = 2048;
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw_params, &buffer_frames);
    snd_pcm_hw_params_set_period_size_near(pcm, hw_params, &period_frames, 0);

    if ((err = snd_pcm_hw_params(pcm, hw_params)) < 0) {
        snd_pcm_close(pcm);
        *out_err = err;
        return err;
    }

    if ((err = snd_pcm_prepare(pcm)) < 0) {
        snd_pcm_close(pcm);
        *out_err = err;
        return err;
    }

    *out_pcm = pcm;
    *out_need_s32 = need_s32;
    *out_err = 0;
    return 0;
}

// Real-time priority for the ALSA feeder thread only (the optical reader stays SCHED_OTHER so
// SCSI waits never starve the system). Needs LimitRTPRIO>=40 (cdplayer.service sets 99); failure is harmless.
#define CDDA_PLAYER_RT_PRIO 40
static void try_set_player_rt_priority(void) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = CDDA_PLAYER_RT_PRIO;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0) {
        fprintf(stderr, "[cdda_engine] SCHED_FIFO no disponible para el hilo de reproducción (%s); usando prioridad normal\n", strerror(rc));
    } else {
        fprintf(stderr, "[cdda_engine] Hilo de reproducción en SCHED_FIFO prio %d\n", CDDA_PLAYER_RT_PRIO);
    }
    fflush(stderr);
}

static void* player_thread_func(void* arg) {
    (void)arg;
    try_set_player_rt_priority();
    snd_pcm_t* pcm = NULL;
    bool need_s32 = false;
    int err = 0;

    const char* dev_name = (g_engine.alsa_device[0] != '\0') ? g_engine.alsa_device : "default";
    char hw_cand[96] = {0};
    const char* chosen_dev = dev_name;

    // Prefer direct hw:<card>,0 over plughw:<card> to completely bypass ALSA plug conversion
    if (strncmp(dev_name, "plughw:", 7) == 0 && dev_name[7] != '\0' && strchr(dev_name + 7, ',') == NULL) {
        snprintf(hw_cand, sizeof(hw_cand), "hw:%.80s,0", dev_name + 7);
        if (open_and_configure_cdda_pcm(hw_cand, &pcm, &need_s32, &err) == 0) {
            chosen_dev = hw_cand;
        } else {
            fprintf(stderr, "[cdda_engine] Direct '%s' unavailable (%s); falling back to '%s'\n",
                    hw_cand, snd_strerror(err), dev_name);
            fflush(stderr);
        }
    }

    if (!pcm) {
        if (open_and_configure_cdda_pcm(dev_name, &pcm, &need_s32, &err) < 0) {
            fprintf(stderr, "[cdda_engine] ALSA open/config('%s') failed: %s (%d)\n",
                    dev_name, snd_strerror(err), err);
            fflush(stderr);
            pthread_mutex_lock(&g_engine.state_mutex);
            if (err == -ENOENT || err == -ENODEV || err == -EBUSY) {
                snprintf(g_engine.error_msg, sizeof(g_engine.error_msg),
                         "DAC SMSL SU-1 no disponible (comprueba entrada USB en el DAC): %s", snd_strerror(err));
                g_engine.state = -3;
            } else {
                snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "ALSA open/config error (%s): %s",
                         dev_name, snd_strerror(err));
                g_engine.state = -1;
            }
            pthread_mutex_unlock(&g_engine.state_mutex);
            pthread_mutex_lock(&g_engine.ring.mutex);
            g_engine.stop_requested = true;
            pthread_cond_broadcast(&g_engine.ring.not_full);
            pthread_mutex_unlock(&g_engine.ring.mutex);
            rip_ring_set_error(&g_engine.rip_ring, -2, "DAC no disponible durante la reproducción");
            return NULL;
        }
    }

    fprintf(stderr, "[cdda_engine] ALSA abierto: %s (%s, 44100 Hz)\n",
            chosen_dev, need_s32 ? "S32_LE bit-perfect <<16" : "S16_LE nativo");
    fflush(stderr);

    pthread_mutex_lock(&g_engine.state_mutex);
    g_engine.active_pcm = pcm;
    g_engine.state = g_engine.pause_requested ? 2 : 1;
    pthread_mutex_unlock(&g_engine.state_mutex);

    #define CHUNK_FRAMES 1024
    uint8_t read_buf[CHUNK_FRAMES * 4];
    int32_t s32_buf[CHUNK_FRAMES * 2];
    int eof_check_counter = 0;

    while (!g_engine.stop_requested) {
        if (g_engine.pause_requested) {
            bool hw_paused = (snd_pcm_pause(pcm, 1) == 0);
            if (!hw_paused) {
                snd_pcm_drop(pcm);
            }
            int pause_ticks = 0;
            while (g_engine.pause_requested && !g_engine.stop_requested) {
                if (++pause_ticks >= 100) { // Check physical eject every ~5000ms while paused
                    pause_ticks = 0;
                    pthread_mutex_lock(&g_engine.state_mutex);
                    int chk_fd = g_engine.cd_fd;
                    pthread_mutex_unlock(&g_engine.state_mutex);
                    if (is_disc_removed_fd(chk_fd)) {
                        pthread_mutex_lock(&g_engine.state_mutex);
                        if (g_engine.cd_fd == chk_fd) {
                            snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "Disco expulsado");
                            g_engine.state = -2;
                            pthread_mutex_unlock(&g_engine.state_mutex);
                            g_engine.stop_requested = true;
                            break;
                        }
                        pthread_mutex_unlock(&g_engine.state_mutex);
                    }
                }
                usleep(50000);
            }
            if (g_engine.stop_requested) break;
            if (hw_paused) {
                if (snd_pcm_pause(pcm, 0) < 0) snd_pcm_prepare(pcm);
            } else {
                snd_pcm_prepare(pcm);
            }
        }

        // If reader finished (ring.eof) and we are draining the RAM buffer, check physical eject (~every 3s)
        if (g_engine.ring.eof && ++eof_check_counter >= 130) {
            eof_check_counter = 0;
            pthread_mutex_lock(&g_engine.state_mutex);
            int chk_fd = g_engine.cd_fd;
            pthread_mutex_unlock(&g_engine.state_mutex);
            if (is_disc_removed_fd(chk_fd)) {
                pthread_mutex_lock(&g_engine.state_mutex);
                if (g_engine.cd_fd == chk_fd) {
                    snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "Disco expulsado");
                    g_engine.state = -2;
                    pthread_mutex_unlock(&g_engine.state_mutex);
                    g_engine.stop_requested = true;
                    break;
                }
                pthread_mutex_unlock(&g_engine.state_mutex);
            }
        }

        size_t n = ring_read(&g_engine.ring, read_buf, sizeof(read_buf), &g_engine.stop_requested);
        if (n == 0) {
            if (g_engine.ring.eof) {
                if (!g_engine.stop_requested) {
                    snd_pcm_drain(pcm);
                }
                break;
            }
            usleep(10000);
            continue;
        }

        snd_pcm_uframes_t frames = n / 4;
        int vl = g_engine.vol_l;
        int vr = g_engine.vol_r;
        bool ml = g_engine.mute_l;
        bool mr = g_engine.mute_r;
        const int16_t* src16 = (const int16_t*)read_buf;

        if (need_s32) {
            // PURE BIT-PERFECT: exact MSB alignment of original 16-bit frames into 32-bit container
            dsp_s16_to_s32(src16, s32_buf, frames * 2);
            if (!(vl == 100 && vr == 100 && !ml && !mr)) {
                dsp_gain_s32_stereo_q31(s32_buf, frames, dsp_vol_to_q31(vl, ml), dsp_vol_to_q31(vr, mr));
            }
        } else {
            if (!(vl == 100 && vr == 100 && !ml && !mr)) {
                int16_t* dst16 = (int16_t*)read_buf;
                for (size_t f = 0; f < frames; f++) {
                    int32_t sl = (ml || vl <= 0) ? 0 : (vl >= 100 ? (int32_t)src16[2 * f] : (int32_t)(((int64_t)src16[2 * f] * vl) / 100));
                    int32_t sr = (mr || vr <= 0) ? 0 : (vr >= 100 ? (int32_t)src16[2 * f + 1] : (int32_t)(((int64_t)src16[2 * f + 1] * vr) / 100));
                    dst16[2 * f] = (int16_t)sl;
                    dst16[2 * f + 1] = (int16_t)sr;
                }
            }
        }

        snd_pcm_uframes_t offset_frames = 0;
        bool dac_err = false;
        while (offset_frames < frames && !g_engine.stop_requested) {
            snd_pcm_sframes_t written = 0;
            if (need_s32) {
                written = snd_pcm_writei(pcm, s32_buf + (offset_frames * 2), frames - offset_frames);
            } else {
                written = snd_pcm_writei(pcm, read_buf + (offset_frames * 4), frames - offset_frames);
            }

            if (written < 0) {
                if (written == -EPIPE) {
                    snd_pcm_prepare(pcm);
                } else if (written == -ESTRPIPE) {
                    while ((err = snd_pcm_resume(pcm)) == -EAGAIN && !g_engine.stop_requested) usleep(100000);
                    if (err < 0) snd_pcm_prepare(pcm);
                } else if (written == -EAGAIN || written == -EINTR) {
                    continue;
                } else {
                    pthread_mutex_lock(&g_engine.state_mutex);
                    snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "DAC desconectado o entrada cambiada a consola");
                    g_engine.state = -3;
                    pthread_mutex_unlock(&g_engine.state_mutex);
                    dac_err = true;
                    rip_ring_set_error(&g_engine.rip_ring, -2, "DAC no disponible durante la reproducción");
                    break;
                }
            } else {
                offset_frames += (snd_pcm_uframes_t)written;
                pthread_mutex_lock(&g_engine.state_mutex);
                g_engine.frames_played += (uint64_t)written;
                pthread_mutex_unlock(&g_engine.state_mutex);
            }
        }
        if (dac_err) break;
    }

    if (g_engine.stop_requested) {
        snd_pcm_drop(pcm);
    }

    pthread_mutex_lock(&g_engine.state_mutex);
    g_engine.active_pcm = NULL;
    pthread_mutex_unlock(&g_engine.state_mutex);

    snd_pcm_close(pcm);

    pthread_mutex_lock(&g_engine.state_mutex);
    if (!g_engine.stop_requested && (g_engine.state == 1 || g_engine.state == 2 || g_engine.state == 3)) {
        g_engine.state = 0; // idle (disc completed)
    }
    pthread_mutex_unlock(&g_engine.state_mutex);

    return NULL;
}

// --- THREAD LIFECYCLE HELPERS ---

static void stop_worker_threads_locked(void) {
    if (!g_engine.threads_running) return;
    g_engine.threads_running = false;

    pthread_mutex_lock(&g_engine.ring.mutex);
    g_engine.stop_requested = true;
    g_engine.pause_requested = false;
    pthread_cond_broadcast(&g_engine.ring.not_empty);
    pthread_cond_broadcast(&g_engine.ring.not_full);
    pthread_mutex_unlock(&g_engine.ring.mutex);

    // No-op if clean EOF already signaled; otherwise wakes reader & spooler immediately
    rip_ring_set_error(&g_engine.rip_ring, -2, "Reproducción detenida");

    pthread_t rt = g_engine.reader_thread;
    pthread_t pt = g_engine.player_thread;

    // Release state_mutex while joining to prevent deadlock
    pthread_mutex_unlock(&g_engine.state_mutex);

    pthread_join(rt, NULL);
    pthread_join(pt, NULL);

    pthread_mutex_lock(&g_engine.state_mutex);
}

// --- PUBLIC API IMPLEMENTATION ---

int cdda_set_device(const char* device_path) {
    if (!device_path || !device_path[0]) return -1;
    pthread_mutex_lock(&g_engine.state_mutex);
    strncpy(g_engine.device_path, device_path, sizeof(g_engine.device_path) - 1);
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

int cdda_init(const char* device_path, int speed_x) {
    if (g_engine.initialized) {
        cdda_stop();
        pthread_mutex_destroy(&g_engine.state_mutex);
        pthread_mutex_destroy(&g_engine.lifecycle_mutex);
        pthread_mutex_destroy(&g_engine.io_mutex);
        pthread_mutex_destroy(&g_engine.ring.mutex);
        pthread_cond_destroy(&g_engine.ring.not_empty);
        pthread_cond_destroy(&g_engine.ring.not_full);
        rip_ring_destroy(&g_engine.rip_ring);
    }

    memset(&g_engine, 0, sizeof(g_engine));

    // Must use PTHREAD_MUTEX_RECURSIVE to prevent self-deadlocks
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_engine.state_mutex, &attr);
    pthread_mutex_init(&g_engine.lifecycle_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_mutex_init(&g_engine.io_mutex, NULL);

    ring_init(&g_engine.ring);
    rip_ring_init(&g_engine.rip_ring);

    g_engine.cd_fd = -1;
    g_engine.speed_x = (speed_x > 0) ? speed_x : 2;
    g_engine.state = 0; // Idle
    g_engine.initialized = true;
    g_engine.vol_l = 100;
    g_engine.vol_r = 100;
    g_engine.mute_l = false;
    g_engine.mute_r = false;

    if (device_path && device_path[0] && access(device_path, F_OK) == 0) {
        strncpy(g_engine.device_path, device_path, sizeof(g_engine.device_path) - 1);
    } else if (access("/dev/sr0", F_OK) == 0) {
        strncpy(g_engine.device_path, "/dev/sr0", sizeof(g_engine.device_path) - 1);
    } else if (access("/dev/sr1", F_OK) == 0) {
        strncpy(g_engine.device_path, "/dev/sr1", sizeof(g_engine.device_path) - 1);
    } else {
        strncpy(g_engine.device_path, "/dev/sr0", sizeof(g_engine.device_path) - 1);
    }

    // Unlock door & set hardware speed limit (whisper-quiet 2x, ~400 RPM) without blocking if no disc
    int fd = open(g_engine.device_path, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        set_hardware_speed(fd, g_engine.speed_x);
        close(fd);
    }
    return 0;
}

int cdda_read_disc_info(CDDiscInfo* out_info) {
    if (!out_info) return -1;
    pthread_mutex_lock(&g_engine.lifecycle_mutex);
    pthread_mutex_lock(&g_engine.state_mutex);

    int fd = g_engine.cd_fd;
    bool need_close = false;
    if (fd < 0) {
        fd = open_cd_device_with_fallback(g_engine.device_path);
        if (fd < 0) {
            pthread_mutex_unlock(&g_engine.state_mutex);
            pthread_mutex_unlock(&g_engine.lifecycle_mutex);
            return -1;
        }
        need_close = true;
    }

    pthread_mutex_lock(&g_engine.io_mutex);
    set_hardware_speed(fd, g_engine.speed_x);
    int ret = read_disc_info_fd(fd, out_info);
    pthread_mutex_unlock(&g_engine.io_mutex);

    if (ret >= 0) {
        g_engine.disc_info = *out_info;
    }

    if (need_close) {
        close(fd);
    }

    pthread_mutex_unlock(&g_engine.state_mutex);
    pthread_mutex_unlock(&g_engine.lifecycle_mutex);
    return ret;
}

static int cdda_play_internal(int track, double seek_sec, const char* alsa_device, int enable_rip) {
    pthread_mutex_lock(&g_engine.lifecycle_mutex);
    pthread_mutex_lock(&g_engine.state_mutex);

    // Stop active playback threads WITHOUT closing cd_fd
    stop_worker_threads_locked();

    g_engine.session_id++;
    g_engine.stop_requested = false;
    g_engine.pause_requested = false;
    g_engine.frames_played = 0;
    g_engine.error_msg[0] = '\0';
    if (alsa_device && alsa_device[0]) {
        strncpy(g_engine.alsa_device, alsa_device, sizeof(g_engine.alsa_device) - 1);
    }

    // Validate existing cd_fd still has a disc
    if (g_engine.cd_fd >= 0 && is_disc_removed_fd(g_engine.cd_fd)) {
        pthread_mutex_lock(&g_engine.io_mutex);
        if (g_engine.cd_fd >= 0) {
            close(g_engine.cd_fd);
            g_engine.cd_fd = -1;
        }
        pthread_mutex_unlock(&g_engine.io_mutex);
        memset(&g_engine.disc_info, 0, sizeof(g_engine.disc_info));
    }

    // Keep spindle motor spinning: reuse open cd_fd if already valid
    bool freshly_opened = false;
    if (g_engine.cd_fd < 0) {
        int fd = open_cd_device_with_fallback(g_engine.device_path);
        if (fd < 0) {
            snprintf(g_engine.error_msg, sizeof(g_engine.error_msg), "Cannot open CD drive: %s", strerror(errno));
            g_engine.state = -1;
            pthread_mutex_unlock(&g_engine.state_mutex);
            pthread_mutex_unlock(&g_engine.lifecycle_mutex);
            return -2;
        }
        pthread_mutex_lock(&g_engine.io_mutex);
        g_engine.cd_fd = fd;
        pthread_mutex_unlock(&g_engine.io_mutex);
        freshly_opened = true;
    }

    pthread_mutex_lock(&g_engine.io_mutex);
    set_hardware_speed(g_engine.cd_fd, g_engine.speed_x);

    // If TOC is not yet loaded or drive was freshly opened, read it
    if (freshly_opened || g_engine.disc_info.track_count <= 0) {
        read_disc_info_fd(g_engine.cd_fd, &g_engine.disc_info);
    }
    pthread_mutex_unlock(&g_engine.io_mutex);

    CDDiscInfo* info = &g_engine.disc_info;
    if (info->track_count <= 0 || track < info->first_track || track > info->last_track) {
        snprintf(g_engine.error_msg, sizeof(g_engine.error_msg),
                 "Invalid track %d (trk_count=%d, first=%d, last=%d)",
                 track, info->track_count, info->first_track, info->last_track);
        g_engine.state = -1;
        pthread_mutex_unlock(&g_engine.state_mutex);
        pthread_mutex_unlock(&g_engine.lifecycle_mutex);
        return -1;
    }

    CDTrack* trk = &info->tracks[track - info->first_track];
    int seek_sectors = (int)(seek_sec * CD_FRAMES_PER_SEC);
    if (seek_sectors < 0) seek_sectors = 0;
    if (seek_sectors >= trk->total_sectors) seek_sectors = trk->total_sectors - 1;
    int start_lba = trk->start_lba + seek_sectors;

    g_engine.current_track = track;
    g_engine.playback_initial_lba = start_lba;
    g_engine.duration_sec = trk->duration_sec;

    g_engine.reader_track = track;
    g_engine.current_read_lba = start_lba;
    g_engine.reader_end_lba = trk->start_lba + trk->total_sectors;

    ring_reset(&g_engine.ring);
    rip_ring_reset(&g_engine.rip_ring, enable_rip != 0);

    g_engine.state = 3; // Starting
    g_engine.threads_running = true;

    pthread_create(&g_engine.reader_thread, NULL, reader_thread_func, NULL);
    pthread_create(&g_engine.player_thread, NULL, player_thread_func, NULL);

    pthread_mutex_unlock(&g_engine.state_mutex);
    pthread_mutex_unlock(&g_engine.lifecycle_mutex);
    return 0;
}

int cdda_play(int track, double seek_sec, const char* alsa_device) {
    return cdda_play_internal(track, seek_sec, alsa_device, 0);
}

int cdda_play_and_rip(int track, double seek_sec, const char* alsa_device) {
    return cdda_play_internal(track, seek_sec, alsa_device, 1);
}

int cdda_pause(void) {
    pthread_mutex_lock(&g_engine.state_mutex);
    if (g_engine.state == 1 || g_engine.state == 3) {
        g_engine.pause_requested = true;
        g_engine.state = 2; // Paused
    }
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

int cdda_resume(void) {
    pthread_mutex_lock(&g_engine.state_mutex);
    if (g_engine.state == 2) {
        g_engine.pause_requested = false;
        g_engine.state = 1; // Playing
    }
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

int cdda_stop(void) {
    pthread_mutex_lock(&g_engine.lifecycle_mutex);
    pthread_mutex_lock(&g_engine.state_mutex);
    stop_worker_threads_locked();

    // Close drive descriptor on explicit stop or eject
    pthread_mutex_lock(&g_engine.io_mutex);
    if (g_engine.cd_fd >= 0) {
        ioctl(g_engine.cd_fd, CDROM_LOCKDOOR, 0);
        close(g_engine.cd_fd);
        g_engine.cd_fd = -1;
    }
    pthread_mutex_unlock(&g_engine.io_mutex);
    memset(&g_engine.disc_info, 0, sizeof(g_engine.disc_info));
    g_engine.state = 0; // Idle
    pthread_mutex_unlock(&g_engine.state_mutex);
    pthread_mutex_unlock(&g_engine.lifecycle_mutex);
    return 0;
}

int cdda_get_status(CDStatus* out_status) {
    if (!out_status) return -1;

    pthread_mutex_lock(&g_engine.state_mutex);
    out_status->state = g_engine.state;
    out_status->buffer_fill_pct = ring_fill_percentage(&g_engine.ring);
    snprintf(out_status->error_msg, sizeof(out_status->error_msg), "%s", g_engine.error_msg);

    if (g_engine.disc_info.track_count > 0 && g_engine.state != 0) {
        // 1 sector = 588 frames (75 sectors/sec * 588 frames = 44100 frames/sec)
        // Accurately map DAC played frames to current playing sector & track
        double current_playing_lba_exact = (double)g_engine.playback_initial_lba + ((double)g_engine.frames_played / 588.0);
        int current_playing_lba = (int)current_playing_lba_exact;

        int cur_trk = g_engine.current_track;
        double elapsed = 0.0;
        double duration = g_engine.duration_sec;

        for (int i = 0; i < g_engine.disc_info.track_count; i++) {
            CDTrack* t = &g_engine.disc_info.tracks[i];
            int next_start = (i + 1 < g_engine.disc_info.track_count) ?
                             g_engine.disc_info.tracks[i+1].start_lba :
                             g_engine.disc_info.leadout_lba;

            if (current_playing_lba >= t->start_lba && current_playing_lba < next_start) {
                cur_trk = t->track_num;
                elapsed = (current_playing_lba_exact - (double)t->start_lba) / 75.0;
                duration = t->duration_sec;
                break;
            }
        }

        if (current_playing_lba >= g_engine.disc_info.leadout_lba) {
            cur_trk = g_engine.disc_info.last_track;
            duration = g_engine.disc_info.tracks[g_engine.disc_info.track_count - 1].duration_sec;
            elapsed = duration;
        }

        g_engine.current_track = cur_trk;
        g_engine.duration_sec = duration;
        out_status->current_track = cur_trk;
        out_status->elapsed_time = elapsed;
        out_status->duration = duration;
    } else {
        out_status->current_track = g_engine.current_track;
        out_status->elapsed_time = 0.0;
        out_status->duration = g_engine.duration_sec;
    }

    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

int cdda_rip_read(unsigned char* out_buf, int max_bytes, int timeout_ms) {
    if (!g_engine.initialized || !out_buf || max_bytes <= 0) {
        return -1;
    }

    RipRingBuffer* rb = &g_engine.rip_ring;
    pthread_mutex_lock(&rb->mutex);
    while (rb->count == 0 && rb->active && !rb->eof && rb->error_code == 0) {
        if (timeout_ms > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            int rc = pthread_cond_timedwait(&rb->not_empty, &rb->mutex, &ts);
            if (rc == ETIMEDOUT) {
                pthread_mutex_unlock(&rb->mutex);
                return -2;
            }
        } else {
            pthread_cond_wait(&rb->not_empty, &rb->mutex);
        }
    }

    if (rb->count > 0) {
        size_t to_read = (size_t)max_bytes;
        if (to_read > rb->count) to_read = rb->count;

        size_t part1 = RIP_RING_BYTES - rb->read_pos;
        if (part1 > to_read) part1 = to_read;
        size_t part2 = to_read - part1;

        memcpy(out_buf, rb->data + rb->read_pos, part1);
        if (part2 > 0) {
            memcpy(out_buf + part1, rb->data, part2);
        }

        rb->read_pos = (rb->read_pos + to_read) % RIP_RING_BYTES;
        rb->count -= to_read;
        pthread_cond_signal(&rb->not_full);
        pthread_mutex_unlock(&rb->mutex);
        return (int)to_read;
    }

    if (rb->eof && rb->error_code == 0) {
        pthread_mutex_unlock(&rb->mutex);
        return 0;
    }

    pthread_mutex_unlock(&rb->mutex);
    return -1;
}

int cdda_rip_get_error(char* out_msg, int max_len) {
    if (!g_engine.initialized) {
        return 0;
    }
    RipRingBuffer* rb = &g_engine.rip_ring;
    pthread_mutex_lock(&rb->mutex);
    int code = rb->error_code;
    if (out_msg && max_len > 0) {
        snprintf(out_msg, (size_t)max_len, "%s", rb->error_msg);
    }
    pthread_mutex_unlock(&rb->mutex);
    return code;
}

void cdda_rip_stop(void) {
    if (!g_engine.initialized) {
        return;
    }
    RipRingBuffer* rb = &g_engine.rip_ring;
    pthread_mutex_lock(&rb->mutex);
    rb->active = false;
    if (!rb->eof && rb->error_code == 0) {
        rb->error_code = -2;
    }
    pthread_cond_broadcast(&rb->not_empty);
    pthread_cond_broadcast(&rb->not_full);
    pthread_mutex_unlock(&rb->mutex);
}

int cdda_set_channel_volume(int vol_l, int vol_r) {
    if (vol_l < 0) vol_l = 0;
    if (vol_l > 100) vol_l = 100;
    if (vol_r < 0) vol_r = 0;
    if (vol_r > 100) vol_r = 100;
    pthread_mutex_lock(&g_engine.state_mutex);
    g_engine.vol_l = vol_l;
    g_engine.vol_r = vol_r;
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

int cdda_set_channel_mute(int mute_l, int mute_r) {
    pthread_mutex_lock(&g_engine.state_mutex);
    if (mute_l >= 0) g_engine.mute_l = (mute_l != 0);
    if (mute_r >= 0) g_engine.mute_r = (mute_r != 0);
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

int cdda_get_channel_volume(int* out_vol_l, int* out_vol_r, int* out_mute_l, int* out_mute_r) {
    pthread_mutex_lock(&g_engine.state_mutex);
    if (out_vol_l) *out_vol_l = g_engine.vol_l;
    if (out_vol_r) *out_vol_r = g_engine.vol_r;
    if (out_mute_l) *out_mute_l = g_engine.mute_l ? 1 : 0;
    if (out_mute_r) *out_mute_r = g_engine.mute_r ? 1 : 0;
    pthread_mutex_unlock(&g_engine.state_mutex);
    return 0;
}

void cdda_close(void) {
    cdda_stop();
    pthread_mutex_destroy(&g_engine.state_mutex);
    pthread_mutex_destroy(&g_engine.lifecycle_mutex);
    pthread_mutex_destroy(&g_engine.io_mutex);
    pthread_mutex_destroy(&g_engine.ring.mutex);
    pthread_cond_destroy(&g_engine.ring.not_empty);
    pthread_cond_destroy(&g_engine.ring.not_full);
    rip_ring_destroy(&g_engine.rip_ring);
}
