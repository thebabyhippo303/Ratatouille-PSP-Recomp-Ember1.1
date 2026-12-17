/* PSP SAS (Sound Audio System) mixer for the ULUS10247 host.
 * Original implementation modeled on the documented PSP SAS behaviour
 * (voice/VAG/ADSR semantics as exercised by PPSSPP's reference HLE).
 * The played-back PCM is written into guest memory exactly like the
 * hardware Media Engine mixer; audible output then goes through the
 * host's sceAudio channel playback.
 */
#pragma once
#include <stdint.h>
struct HostMachine;

int sas_init(struct HostMachine* m, uint32_t core, int grain, int maxVoices, int outputMode, int sampleRate);
int sas_set_grain(struct HostMachine* m, uint32_t core, int grain);
int sas_get_grain(struct HostMachine* m, uint32_t core);
int sas_set_output_mode(struct HostMachine* m, uint32_t core, int mode);
int sas_get_output_mode(struct HostMachine* m, uint32_t core);
int sas_set_voice(struct HostMachine* m, uint32_t core, int voice, uint32_t vagAddr, int size, int loop);
int sas_set_voice_pcm(struct HostMachine* m, uint32_t core, int voice, uint32_t pcmAddr, int size, int loopPos);
int sas_set_pitch(struct HostMachine* m, uint32_t core, int voice, int pitch);
int sas_set_volume(struct HostMachine* m, uint32_t core, int voice, int l, int r, int el, int er);
int sas_set_adsr(struct HostMachine* m, uint32_t core, int voice, int flag, int a, int d, int s, int r);
int sas_set_adsr_mode(struct HostMachine* m, uint32_t core, int voice, int flag, int a, int d, int s, int r);
int sas_set_simple_adsr(struct HostMachine* m, uint32_t core, int voice, uint32_t env1, uint32_t env2);
int sas_set_sl(struct HostMachine* m, uint32_t core, int voice, int level);
int sas_get_envelope_height(struct HostMachine* m, uint32_t core, int voice);
int sas_key_on(struct HostMachine* m, uint32_t core, int voice);
int sas_key_off(struct HostMachine* m, uint32_t core, int voice);
int sas_set_pause(struct HostMachine* m, uint32_t core, uint32_t voicebit, int pause);
uint32_t sas_get_pause_flag(struct HostMachine* m, uint32_t core);
uint32_t sas_get_end_flag(struct HostMachine* m, uint32_t core);
int sas_set_noise(struct HostMachine* m, uint32_t core, int voice, int freq);
int sas_rev_type(struct HostMachine* m, uint32_t core, int type);
int sas_rev_param(struct HostMachine* m, uint32_t core, int delay, int feedback);
int sas_rev_evol(struct HostMachine* m, uint32_t core, int lv, int rv);
int sas_rev_von(struct HostMachine* m, uint32_t core, int dry, int wet);
void sas_core(struct HostMachine* m, uint32_t core, uint32_t outAddr);
void sas_core_with_mix(struct HostMachine* m, uint32_t core, uint32_t inoutAddr, int leftVol, int rightVol);
