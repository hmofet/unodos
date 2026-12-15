/* q8b/gpu.h - the Adreno 690 (gpu.c). */
#ifndef Q8B_GPU_H
#define Q8B_GPU_H

int  q8b_gpu_start(void);      /* once, after the boot volume is readable; 1 = it runs */
int  q8b_gpu_up(void);

/* Scale the changed part of the desktop onto the screen. 1 = done, 0 = no GPU, -1 = it just
 * died: redraw everything. uefi_main.c calls this as UNO_PORT_PRESENT. */
int  q8b_gpu_present(const unsigned *px, int w, int h, const unsigned char *dirty, const short *x0, const short *x1,
                     int ox, int oy, int ow, int oh, int swap);

/* One 3D frame: begin, triangles (3 x {x, y, z, r, g, b}), end. u3d_adreno.c uses these. */
int  q8b_gpu_3d_begin(int w, int h, unsigned rgb);
void q8b_gpu_3d_tri(const float *v18);
int  q8b_gpu_3d_end(unsigned *dst);

void q8b_gpu_stop(void);       /* before a reset */

#endif
