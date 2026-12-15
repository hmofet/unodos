/* q8b/u3d_adreno.c - uno3d on the board's GPU (gpu.c does the work).
 *
 * The GPU is optional: its firmware may not be on the stick, and it may fail. Every
 * frame asks again, and a frame the GPU will not take is drawn by the software
 * backend, so a 3D program never sees the difference.
 */
#include "../uno3d/uno3d_backend.h"
#include "gpu.h"
#include "fb.h"

_Static_assert(sizeof(u3d_stri) == 72 && __builtin_offsetof(u3d_sv, r) == 12, "gpu.c feeds these to the GPU as they are");

static int g_on;                                /* the GPU has this frame */

static char g_name[24] = "adreno 690";

static int ad_init(int w, int h)
{
    const char *n = q8b_gpu_up() ? "adreno 690" : "software (no GPU)";
    int i;
    for (i = 0; (g_name[i] = n[i]) != 0; i++) ;
    return u3d_backend_soft.init(w, h);         /* always: it may have to take over */
}
static void ad_shutdown(void) { u3d_backend_soft.shutdown(); }
static void ad_clear(unsigned char r, unsigned char g, unsigned char b)
{
    g_on = q8b_gpu_3d_begin(FB_W, FB_H, r | g << 8 | (unsigned)b << 16);
    if (!g_on) u3d_backend_soft.clear(r, g, b);
}
static void ad_tri(const u3d_stri *t)
{
    if (g_on) q8b_gpu_3d_tri(&t->v[0].sx);
    else u3d_backend_soft.tri(t);
}
static void ad_flush(void) { if (g_on) q8b_gpu_3d_end((unsigned *)fb); g_on = 0; }
static void ad_present(void) { }                /* the shell shows fb */

const u3d_backend u3d_backend_adreno = {
    g_name, U3D_CAP_HW | U3D_CAP_ZBUFFER | U3D_CAP_GOURAUD,
    ad_init, ad_shutdown, ad_clear, ad_tri, ad_flush, ad_present
};
