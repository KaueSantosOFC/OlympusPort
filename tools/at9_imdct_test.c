/* Host test of LibAtrac9's single-precision IMDCT (imdct.c, log 212) against the original double
 * version: the same spectra frame after frame (the overlap carries between frames), the output
 * compared in 16-bit PCM steps as decoder.c rounds it.
 *   gcc -O2 -I third_party/LibAtrac9/C/src tools/at9_imdct_test.c \
 *       $(ls third_party/LibAtrac9/C/src/*.c | grep -v decinit.c) -lm -o at9t && ./at9t */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "decinit.c" /* its static table generators */
#include "imdct.h"

extern volatile int g_at9_imdct_f32;

static double rnd(void) { return (double)rand() / RAND_MAX * 2.0 - 1.0; }

int main(void)
{
    int fails = 0;
    for (int bits = 6; bits <= 8; bits++)
    {
        InitMdctTables(bits);
        const int size = 1 << bits;
        Mdct ref = {0}, f32 = {0};
        ref.Bits = f32.Bits = bits;
        double worst = 0, sum = 0; long n = 0, diff16 = 0, total16 = 0;
        srand(1234 + bits);
        for (int frame = 0; frame < 4000; frame++)
        {
            double spectra[256], a[256], b[256];
            /* loud and quiet frames, a few near full scale (decoded spectra are in PCM units) */
            const double scale = (frame % 7 == 0) ? 30000.0 : (frame % 3 == 0) ? 50.0 : 4000.0;
            for (int i = 0; i < size; i++) spectra[i] = rnd() * scale * (i < size / 2 ? 1.0 : 0.3);
            g_at9_imdct_f32 = 0; RunImdct(&ref, spectra, a);
            g_at9_imdct_f32 = 1; RunImdct(&f32, spectra, b);
            for (int i = 0; i < size; i++)
            {
                const double e = fabs(a[i] - b[i]);
                if (e > worst) worst = e;
                sum += e; n++;
                total16++;
                if (lrint(a[i]) != lrint(b[i])) diff16++;
            }
        }
        printf("bits %d: erro max %.5f, medio %.6f (passos de PCM 16 bits); amostras com PCM diferente %.3f%%\n",
               bits, worst, sum / n, 100.0 * diff16 / total16);
        if (worst > 0.5) fails++;
    }
    puts(fails ? "FALHOU" : "OK");
    return fails;
}
