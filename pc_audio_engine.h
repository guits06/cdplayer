#ifndef PC_AUDIO_ENGINE_H
#define PC_AUDIO_ENGINE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int pc_audio_init(void);
int pc_audio_start_session(const char* alsa_card_id, uint16_t preferred_port);
void pc_audio_stop_session(void);
void pc_audio_set_volume(int vol_l, int vol_r, int mute_l, int mute_r);
int pc_audio_is_running(void);
uint32_t pc_audio_get_sample_rate(void);
void pc_audio_get_error(char* out_buf, int buf_len);
void pc_audio_close(void);

#ifdef __cplusplus
}
#endif

#endif /* PC_AUDIO_ENGINE_H */
