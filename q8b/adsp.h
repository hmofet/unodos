/* q8b/adsp.h - sound through the audio DSP (adsp.c). snd_pcm.c's port seam. */
#ifndef Q8B_ADSP_H
#define Q8B_ADSP_H

int       uno_snd_port_init(void);             /* 1 = the DSP is playing the ring   */
short    *uno_snd_port_ring(unsigned *frames); /* interleaved L/R, 48 kHz           */
unsigned  uno_snd_port_pos(void);              /* the DSP's read position, in frames */
void      uno_snd_port_kick(void);             /* call after writing the ring       */
void      uno_snd_port_stop(void);             /* before a reset                     */
unsigned  uno_snd_port_blocks(void);           /* blocks played since the start     */

#endif
