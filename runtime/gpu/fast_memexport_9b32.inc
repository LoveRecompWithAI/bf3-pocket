// C++20, runtime/gpu/fast_memexport_9b32.inc, Native fast-path for BF3 Xenos MemExport PS 0x9b32e83bba21df3d (756 words)
// Compresses a 4x4 RGBA texel block from tf0 into a 16-byte DXT5 (BC3) block exported via eM0/eM1 using tiled index LUT tf1.
#if defined(__x86_64__)
#define BF3_FAST_MEMEXP_TARGET __attribute__((target("sse4.1"), flatten))
#else
#define BF3_FAST_MEMEXP_TARGET __attribute__((flatten))
#endif

template <class SampleSlot1Fn>
BF3_FAST_MEMEXP_TARGET static void ExecuteFastPs9b32Pixel(
    float r0x, float r0y, float r0z, float r0w,
    const float c0[4], const float c1[4],
    const float c251[4], const float c252[4], const float c253[4],
    const float c254[4], const float c255[4],
    const float tap[4][4][4],
    SampleSlot1Fn&& sampleSlot1R,
    float eA[4], float eM[5][4])
{
    float r[23][4]{};
    r[0][0] = r0x; r[0][1] = r0y; r[0][2] = r0z; r[0][3] = r0w;
    float prevScalar = 0.0f;
// Auto-generated & bit-exact verified from Xenos ucode 0x9b32e83bba21df3d (756 words)
r[4][0] = tap[3][3][0];
r[4][1] = tap[3][3][3];
r[4][2] = tap[3][3][1];
r[4][3] = tap[3][3][2];
r[5][0] = tap[3][2][3];
r[5][1] = tap[3][2][0];
r[5][2] = tap[3][2][1];
r[5][3] = tap[3][2][2];
r[6][0] = tap[3][1][3];
r[6][1] = tap[3][1][0];
r[6][2] = tap[3][1][1];
r[6][3] = tap[3][1][2];
r[7][0] = tap[3][0][3];
r[7][1] = tap[3][0][0];
r[7][2] = tap[3][0][1];
r[7][3] = tap[3][0][2];
r[8][0] = tap[2][3][3];
r[8][1] = tap[2][3][0];
r[8][2] = tap[2][3][1];
r[8][3] = tap[2][3][2];
r[9][0] = tap[2][2][3];
r[9][1] = tap[2][2][0];
r[9][2] = tap[2][2][1];
r[9][3] = tap[2][2][2];
r[10][0] = tap[2][1][3];
r[10][1] = tap[2][1][0];
r[10][2] = tap[2][1][1];
r[10][3] = tap[2][1][2];
r[11][0] = tap[2][0][3];
r[11][1] = tap[2][0][0];
r[11][2] = tap[2][0][1];
r[11][3] = tap[2][0][2];
r[12][0] = tap[1][3][3];
r[12][1] = tap[1][3][0];
r[12][2] = tap[1][3][1];
r[12][3] = tap[1][3][2];
r[13][0] = tap[1][2][3];
r[13][1] = tap[1][2][0];
r[13][2] = tap[1][2][1];
r[13][3] = tap[1][2][2];
r[14][0] = tap[1][1][3];
r[14][1] = tap[1][1][0];
r[14][2] = tap[1][1][1];
r[14][3] = tap[1][1][2];
r[15][0] = tap[1][0][3];
r[15][1] = tap[1][0][0];
r[15][2] = tap[1][0][1];
r[15][3] = tap[1][0][2];
r[16][0] = tap[0][3][3];
r[16][1] = tap[0][3][0];
r[16][2] = tap[0][3][1];
r[16][3] = tap[0][3][2];
r[17][0] = tap[0][2][3];
r[17][1] = tap[0][2][0];
r[17][2] = tap[0][2][1];
r[17][3] = tap[0][2][2];
r[19][0] = tap[0][0][3];
r[19][1] = tap[0][0][0];
r[19][2] = tap[0][0][1];
r[19][3] = tap[0][0][2];
r[18][0] = tap[0][1][3];
r[18][1] = tap[0][1][0];
r[18][2] = tap[0][1][1];
r[18][3] = tap[0][1][2];
{   float vr0 = ((r[19][1] < r[18][1]) ? r[19][1] : r[18][1]);   float vr1 = ((r[19][2] < r[18][2]) ? r[19][2] : r[18][2]);   float vr2 = ((r[19][3] < r[18][3]) ? r[19][3] : r[18][3]);   float vr3 = ((r[19][0] < r[18][0]) ? r[19][0] : r[18][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[18][1] >= r[19][1]) ? r[18][1] : r[19][1]);   float vr1 = ((r[18][2] >= r[19][2]) ? r[18][2] : r[19][2]);   float vr2 = ((r[18][3] >= r[19][3]) ? r[18][3] : r[19][3]);   float vr3 = ((r[18][0] >= r[19][0]) ? r[18][0] : r[19][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[17][1]) ? r[1][0] : r[17][1]);   float vr1 = ((r[1][1] >= r[17][2]) ? r[1][1] : r[17][2]);   float vr2 = ((r[1][2] >= r[17][3]) ? r[1][2] : r[17][3]);   float vr3 = ((r[1][3] >= r[17][0]) ? r[1][3] : r[17][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[17][1]) ? r[2][0] : r[17][1]);   float vr1 = ((r[2][1] < r[17][2]) ? r[2][1] : r[17][2]);   float vr2 = ((r[2][2] < r[17][3]) ? r[2][2] : r[17][3]);   float vr3 = ((r[2][3] < r[17][0]) ? r[2][3] : r[17][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][0] < r[16][1]) ? r[2][0] : r[16][1]);   float vr1 = ((r[2][1] < r[16][2]) ? r[2][1] : r[16][2]);   float vr2 = ((r[2][2] < r[16][3]) ? r[2][2] : r[16][3]);   float vr3 = ((r[2][3] < r[16][0]) ? r[2][3] : r[16][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[16][1]) ? r[1][0] : r[16][1]);   float vr1 = ((r[1][1] >= r[16][2]) ? r[1][1] : r[16][2]);   float vr2 = ((r[1][2] >= r[16][3]) ? r[1][2] : r[16][3]);   float vr3 = ((r[1][3] >= r[16][0]) ? r[1][3] : r[16][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[15][1]) ? r[1][0] : r[15][1]);   float vr1 = ((r[1][1] >= r[15][2]) ? r[1][1] : r[15][2]);   float vr2 = ((r[1][2] >= r[15][3]) ? r[1][2] : r[15][3]);   float vr3 = ((r[1][3] >= r[15][0]) ? r[1][3] : r[15][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[15][1]) ? r[2][0] : r[15][1]);   float vr1 = ((r[2][1] < r[15][2]) ? r[2][1] : r[15][2]);   float vr2 = ((r[2][2] < r[15][3]) ? r[2][2] : r[15][3]);   float vr3 = ((r[2][3] < r[15][0]) ? r[2][3] : r[15][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][0] < r[14][1]) ? r[2][0] : r[14][1]);   float vr1 = ((r[2][1] < r[14][2]) ? r[2][1] : r[14][2]);   float vr2 = ((r[2][2] < r[14][3]) ? r[2][2] : r[14][3]);   float vr3 = ((r[2][3] < r[14][0]) ? r[2][3] : r[14][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[14][1]) ? r[1][0] : r[14][1]);   float vr1 = ((r[1][1] >= r[14][2]) ? r[1][1] : r[14][2]);   float vr2 = ((r[1][2] >= r[14][3]) ? r[1][2] : r[14][3]);   float vr3 = ((r[1][3] >= r[14][0]) ? r[1][3] : r[14][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[13][1]) ? r[1][0] : r[13][1]);   float vr1 = ((r[1][1] >= r[13][2]) ? r[1][1] : r[13][2]);   float vr2 = ((r[1][2] >= r[13][3]) ? r[1][2] : r[13][3]);   float vr3 = ((r[1][3] >= r[13][0]) ? r[1][3] : r[13][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[13][1]) ? r[2][0] : r[13][1]);   float vr1 = ((r[2][1] < r[13][2]) ? r[2][1] : r[13][2]);   float vr2 = ((r[2][2] < r[13][3]) ? r[2][2] : r[13][3]);   float vr3 = ((r[2][3] < r[13][0]) ? r[2][3] : r[13][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][0] < r[12][1]) ? r[2][0] : r[12][1]);   float vr1 = ((r[2][1] < r[12][2]) ? r[2][1] : r[12][2]);   float vr2 = ((r[2][2] < r[12][3]) ? r[2][2] : r[12][3]);   float vr3 = ((r[2][3] < r[12][0]) ? r[2][3] : r[12][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[12][1]) ? r[1][0] : r[12][1]);   float vr1 = ((r[1][1] >= r[12][2]) ? r[1][1] : r[12][2]);   float vr2 = ((r[1][2] >= r[12][3]) ? r[1][2] : r[12][3]);   float vr3 = ((r[1][3] >= r[12][0]) ? r[1][3] : r[12][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[11][1]) ? r[1][0] : r[11][1]);   float vr1 = ((r[1][1] >= r[11][2]) ? r[1][1] : r[11][2]);   float vr2 = ((r[1][2] >= r[11][3]) ? r[1][2] : r[11][3]);   float vr3 = ((r[1][3] >= r[11][0]) ? r[1][3] : r[11][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[11][1]) ? r[2][0] : r[11][1]);   float vr1 = ((r[2][1] < r[11][2]) ? r[2][1] : r[11][2]);   float vr2 = ((r[2][2] < r[11][3]) ? r[2][2] : r[11][3]);   float vr3 = ((r[2][3] < r[11][0]) ? r[2][3] : r[11][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][0] < r[10][1]) ? r[2][0] : r[10][1]);   float vr1 = ((r[2][1] < r[10][2]) ? r[2][1] : r[10][2]);   float vr2 = ((r[2][2] < r[10][3]) ? r[2][2] : r[10][3]);   float vr3 = ((r[2][3] < r[10][0]) ? r[2][3] : r[10][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[10][1]) ? r[1][0] : r[10][1]);   float vr1 = ((r[1][1] >= r[10][2]) ? r[1][1] : r[10][2]);   float vr2 = ((r[1][2] >= r[10][3]) ? r[1][2] : r[10][3]);   float vr3 = ((r[1][3] >= r[10][0]) ? r[1][3] : r[10][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[9][1]) ? r[1][0] : r[9][1]);   float vr1 = ((r[1][1] >= r[9][2]) ? r[1][1] : r[9][2]);   float vr2 = ((r[1][2] >= r[9][3]) ? r[1][2] : r[9][3]);   float vr3 = ((r[1][3] >= r[9][0]) ? r[1][3] : r[9][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[9][1]) ? r[2][0] : r[9][1]);   float vr1 = ((r[2][1] < r[9][2]) ? r[2][1] : r[9][2]);   float vr2 = ((r[2][2] < r[9][3]) ? r[2][2] : r[9][3]);   float vr3 = ((r[2][3] < r[9][0]) ? r[2][3] : r[9][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][0] < r[8][1]) ? r[2][0] : r[8][1]);   float vr1 = ((r[2][1] < r[8][2]) ? r[2][1] : r[8][2]);   float vr2 = ((r[2][2] < r[8][3]) ? r[2][2] : r[8][3]);   float vr3 = ((r[2][3] < r[8][0]) ? r[2][3] : r[8][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[8][1]) ? r[1][0] : r[8][1]);   float vr1 = ((r[1][1] >= r[8][2]) ? r[1][1] : r[8][2]);   float vr2 = ((r[1][2] >= r[8][3]) ? r[1][2] : r[8][3]);   float vr3 = ((r[1][3] >= r[8][0]) ? r[1][3] : r[8][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[7][1]) ? r[1][0] : r[7][1]);   float vr1 = ((r[1][1] >= r[7][2]) ? r[1][1] : r[7][2]);   float vr2 = ((r[1][2] >= r[7][3]) ? r[1][2] : r[7][3]);   float vr3 = ((r[1][3] >= r[7][0]) ? r[1][3] : r[7][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[7][1]) ? r[2][0] : r[7][1]);   float vr1 = ((r[2][1] < r[7][2]) ? r[2][1] : r[7][2]);   float vr2 = ((r[2][2] < r[7][3]) ? r[2][2] : r[7][3]);   float vr3 = ((r[2][3] < r[7][0]) ? r[2][3] : r[7][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][0] < r[6][1]) ? r[2][0] : r[6][1]);   float vr1 = ((r[2][1] < r[6][2]) ? r[2][1] : r[6][2]);   float vr2 = ((r[2][2] < r[6][3]) ? r[2][2] : r[6][3]);   float vr3 = ((r[2][3] < r[6][0]) ? r[2][3] : r[6][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[6][1]) ? r[1][0] : r[6][1]);   float vr1 = ((r[1][1] >= r[6][2]) ? r[1][1] : r[6][2]);   float vr2 = ((r[1][2] >= r[6][3]) ? r[1][2] : r[6][3]);   float vr3 = ((r[1][3] >= r[6][0]) ? r[1][3] : r[6][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[5][1]) ? r[1][0] : r[5][1]);   float vr1 = ((r[1][1] >= r[5][2]) ? r[1][1] : r[5][2]);   float vr2 = ((r[1][2] >= r[5][3]) ? r[1][2] : r[5][3]);   float vr3 = ((r[1][3] >= r[5][0]) ? r[1][3] : r[5][0]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[2][0] < r[5][1]) ? r[2][0] : r[5][1]);   float vr1 = ((r[2][1] < r[5][2]) ? r[2][1] : r[5][2]);   float vr2 = ((r[2][2] < r[5][3]) ? r[2][2] : r[5][3]);   float vr3 = ((r[2][3] < r[5][0]) ? r[2][3] : r[5][0]);   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = ((r[2][3] < r[4][1]) ? r[2][3] : r[4][1]);   float vr1 = ((r[2][1] < r[4][2]) ? r[2][1] : r[4][2]);   float vr2 = ((r[2][0] < r[4][0]) ? r[2][0] : r[4][0]);   float vr3 = ((r[2][2] < r[4][3]) ? r[2][2] : r[4][3]);   r[3][0] = vr0;   r[3][1] = vr1;   r[3][2] = vr2;   r[3][3] = vr3; }
{   float vr0 = ((r[1][0] >= r[4][0]) ? r[1][0] : r[4][0]);   float vr1 = ((r[1][3] >= r[4][1]) ? r[1][3] : r[4][1]);   float vr2 = ((r[1][2] >= r[4][3]) ? r[1][2] : r[4][3]);   float vr3 = ((r[1][1] >= r[4][2]) ? r[1][1] : r[4][2]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = r[0][1];   float vr1 = r[0][0];   float vr2 = r[0][2];   float vr3 = r[0][3];   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3; }
{   float vr0 = (r[1][1] + (-r[3][0]));   r[0][0] = vr0; }
{   float vr2 = (r[1][1] + (-r[19][0]));   const float sr = ((r[0][0] != 0.0f) ? (1.0f / r[0][0]) : 0.0f); prevScalar = sr;   r[4][2] = vr2;   r[0][0] = sr; }
{   float vr0 = (r[0][0] * c252[1]);   const float sr = (c255[3] * r[3][0]); prevScalar = sr;   r[0][0] = vr0;   r[4][0] = sr; }
{   float vr3 = (r[0][0] * r[4][2]);   const float sr = (c255[3] * r[1][1]); prevScalar = sr;   r[4][3] = vr3;   r[4][2] = sr; }
{   float vr0 = (r[4][0] + c255[1]);   float vr2 = (r[4][2] + c255[1]);   float vr3 = (r[4][3] + c255[1]);   r[4][0] = vr0;   r[4][2] = vr2;   r[4][3] = vr3; }
{   float vr0 = __builtin_floorf(r[4][0]);   float vr2 = __builtin_floorf(r[4][2]);   const float sr = __builtin_floorf(r[4][3]); prevScalar = sr;   r[4][0] = vr0;   r[4][2] = vr2;   r[5][3] = sr; }
{   float vr0 = (r[4][0] * c252[3] + r[4][2]);   r[4][0] = vr0; }
{   float vr2 = (r[1][1] + (-r[18][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr3 = __builtin_floorf(r[4][2]);   r[8][3] = vr3; }
{   float vr2 = (r[1][1] + (-r[17][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr2 = __builtin_floorf(r[4][2]);   r[8][2] = vr2; }
{   float vr2 = (r[1][1] + (-r[16][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr1 = __builtin_floorf(r[4][2]);   r[7][1] = vr1; }
{   float vr2 = (r[1][1] + (-r[15][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr2 = __builtin_floorf(r[4][2]);   r[6][2] = vr2; }
{   float vr2 = (r[1][1] + (-r[14][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr1 = __builtin_floorf(r[4][2]);   r[5][1] = vr1; }
{   float vr2 = (r[1][1] + (-r[13][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr1 = __builtin_floorf(r[4][2]);   r[8][1] = vr1; }
{   float vr2 = (r[1][1] + (-r[12][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr2 = __builtin_floorf(r[4][2]);   r[7][2] = vr2; }
{   float vr2 = (r[1][1] + (-r[11][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr1 = __builtin_floorf(r[4][2]);   r[6][1] = vr1; }
{   float vr2 = (r[1][1] + (-r[10][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr3 = __builtin_floorf(r[4][2]);   r[6][3] = vr3; }
{   float vr2 = (r[1][1] + (-r[9][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr2 = __builtin_floorf(r[4][2]);   r[5][2] = vr2; }
{   float vr2 = (r[1][1] + (-r[8][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr0 = __builtin_floorf(r[4][2]);   r[8][0] = vr0; }
{   float vr2 = (r[1][1] + (-r[7][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr3 = __builtin_floorf(r[4][2]);   r[7][3] = vr3; }
{   float vr2 = (r[1][1] + (-r[6][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr0 = __builtin_floorf(r[4][2]);   r[7][0] = vr0; }
{   float vr2 = (r[1][1] + (-r[5][0]));   r[4][2] = vr2; }
{   float vr2 = (r[0][0] * r[4][2] + c255[1]);   r[4][2] = vr2; }
{   float vr0 = __builtin_floorf(r[4][2]);   r[6][0] = vr0; }
{   float vr1 = (r[1][1] + (-r[4][1]));   r[4][1] = vr1; }
{   float vr1 = (r[0][0] * r[4][1] + c255[1]);   r[4][1] = vr1; }
{   float vr0 = __builtin_floorf(r[4][1]);   r[5][0] = vr0; }
{   float vr0 = (r[8][3] + c254[3]);   float vr1 = (r[8][0] + c254[3]);   float vr2 = (r[8][2] + c254[3]);   float vr3 = (r[8][1] + c254[3]);   r[12][0] = vr0;   r[12][1] = vr1;   r[12][2] = vr2;   r[12][3] = vr3; }
{   float vr0 = (r[7][2] + c254[3]);   float vr1 = (r[7][1] + c254[3]);   float vr2 = (r[7][0] + c254[3]);   float vr3 = (r[7][3] + c254[3]);   r[11][0] = vr0;   r[11][1] = vr1;   r[11][2] = vr2;   r[11][3] = vr3; }
{   float vr0 = (r[6][3] + c254[3]);   float vr1 = (r[6][0] + c254[3]);   float vr2 = (r[6][1] + c254[3]);   float vr3 = (r[6][2] + c254[3]);   r[9][0] = vr0;   r[9][1] = vr1;   r[9][2] = vr2;   r[9][3] = vr3; }
{   float vr0 = (r[5][3] + c254[3]);   float vr1 = (r[5][1] + c254[3]);   float vr2 = (r[5][2] + c254[3]);   float vr3 = (r[5][0] + c254[3]);   r[10][0] = vr0;   r[10][1] = vr1;   r[10][2] = vr2;   r[10][3] = vr3; }
{   float vr0 = ((r[8][3] == c252[1]) ? 1.0f : 0.0f);   float vr1 = ((r[8][2] == c252[1]) ? 1.0f : 0.0f);   float vr2 = ((r[8][0] == c252[1]) ? 1.0f : 0.0f);   float vr3 = ((r[8][1] == c252[1]) ? 1.0f : 0.0f);   r[13][0] = vr0;   r[13][1] = vr1;   r[13][2] = vr2;   r[13][3] = vr3; }
{   float vr0 = ((r[7][2] == c252[1]) ? 1.0f : 0.0f);   float vr1 = ((r[7][1] == c252[1]) ? 1.0f : 0.0f);   float vr2 = ((r[7][0] == c252[1]) ? 1.0f : 0.0f);   float vr3 = ((r[7][3] == c252[1]) ? 1.0f : 0.0f);   r[14][0] = vr0;   r[14][1] = vr1;   r[14][2] = vr2;   r[14][3] = vr3; }
{   float vr0 = ((r[6][0] == c252[1]) ? 1.0f : 0.0f);   float vr1 = ((r[6][3] == c252[1]) ? 1.0f : 0.0f);   float vr2 = ((r[6][1] == c252[1]) ? 1.0f : 0.0f);   float vr3 = ((r[6][2] == c252[1]) ? 1.0f : 0.0f);   r[15][0] = vr0;   r[15][1] = vr1;   r[15][2] = vr2;   r[15][3] = vr3; }
{   float vr0 = ((r[5][3] == c252[1]) ? 1.0f : 0.0f);   float vr1 = ((r[5][1] == c252[1]) ? 1.0f : 0.0f);   float vr2 = ((r[5][2] == c252[1]) ? 1.0f : 0.0f);   float vr3 = ((r[5][0] == c252[1]) ? 1.0f : 0.0f);   r[16][0] = vr0;   r[16][1] = vr1;   r[16][2] = vr2;   r[16][3] = vr3; }
{   float vr0 = ((r[16][0] > 0.0f) ? c254[3] : r[10][0]);   float vr1 = ((r[16][1] > 0.0f) ? c254[3] : r[10][1]);   float vr2 = ((r[16][2] > 0.0f) ? c254[3] : r[10][2]);   float vr3 = ((r[16][3] > 0.0f) ? c254[3] : r[10][3]);   r[10][0] = vr0;   r[10][1] = vr1;   r[10][2] = vr2;   r[10][3] = vr3; }
{   float vr0 = ((r[15][2] > 0.0f) ? c254[3] : r[9][2]);   float vr1 = ((r[15][0] > 0.0f) ? c254[3] : r[9][1]);   float vr2 = ((r[15][1] > 0.0f) ? c254[3] : r[9][0]);   float vr3 = ((r[15][3] > 0.0f) ? c254[3] : r[9][3]);   r[9][0] = vr0;   r[9][1] = vr1;   r[9][2] = vr2;   r[9][3] = vr3; }
{   float vr0 = ((r[14][3] > 0.0f) ? c254[3] : r[11][3]);   float vr1 = ((r[14][0] > 0.0f) ? c254[3] : r[11][0]);   float vr2 = ((r[14][2] > 0.0f) ? c254[3] : r[11][2]);   float vr3 = ((r[14][1] > 0.0f) ? c254[3] : r[11][1]);   r[11][0] = vr0;   r[11][1] = vr1;   r[11][2] = vr2;   r[11][3] = vr3; }
{   float vr0 = ((r[13][1] > 0.0f) ? c254[3] : r[12][2]);   float vr1 = ((r[13][2] > 0.0f) ? c254[3] : r[12][1]);   float vr2 = ((r[13][0] > 0.0f) ? c254[3] : r[12][0]);   float vr3 = ((r[13][3] > 0.0f) ? c254[3] : r[12][3]);   r[12][0] = vr0;   r[12][1] = vr1;   r[12][2] = vr2;   r[12][3] = vr3; }
{   float vr1 = ((r[8][3] == 0.0f) ? c254[2] : r[12][2]);   float vr2 = ((r[8][1] == 0.0f) ? c254[2] : r[12][3]);   float vr3 = ((r[8][0] == 0.0f) ? c254[2] : r[12][1]);   r[4][1] = vr1;   r[4][2] = vr2;   r[4][3] = vr3; }
{   float vr0 = ((r[8][2] == 0.0f) ? c254[2] : r[12][0]);   r[8][0] = vr0; }
{   float vr1 = ((r[7][3] == 0.0f) ? c254[2] : r[11][0]);   float vr2 = ((r[7][2] == 0.0f) ? c254[2] : r[11][1]);   r[8][1] = vr1;   r[8][2] = vr2; }
{   float vr0 = ((r[7][1] == 0.0f) ? c254[2] : r[11][3]);   float vr1 = ((r[7][0] == 0.0f) ? c254[2] : r[11][2]);   r[7][0] = vr0;   r[7][1] = vr1; }
{   float vr2 = ((r[6][1] == 0.0f) ? c254[2] : r[9][0]);   r[7][2] = vr2; }
{   float vr0 = ((r[5][3] == 0.0f) ? c254[2] : r[10][0]);   float vr1 = ((r[5][1] == 0.0f) ? c254[2] : r[10][1]);   float vr2 = ((r[5][0] == 0.0f) ? c254[2] : r[10][3]);   float vr3 = ((r[5][2] == 0.0f) ? c254[2] : r[10][2]);   r[5][0] = vr0;   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3; }
{   float vr0 = ((r[6][0] == 0.0f) ? c254[2] : r[9][1]);   float vr1 = ((r[6][2] == 0.0f) ? c254[2] : r[9][3]);   float vr2 = ((r[6][3] == 0.0f) ? c254[2] : r[9][2]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2; }
{   float vr0 = (r[5][1] * c252[2] + r[6][1]);   float vr1 = (r[5][2] * c252[2] + r[6][0]);   float vr2 = (r[5][3] * c252[2] + r[6][2]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2; }
{   float vr0 = (r[6][0] * c252[2] + r[7][0]);   float vr1 = (r[6][1] * c252[2] + r[7][1]);   float vr2 = (r[6][2] * c252[2] + r[7][2]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2; }
{   float vr0 = (r[6][0] * c252[2] + r[8][0]);   float vr1 = (r[6][1] * c252[2] + r[8][1]);   float vr2 = (r[6][2] * c252[2] + r[8][2]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2; }
{   float vr1 = (r[6][2] * c252[2] + r[4][2]);   float vr2 = (r[6][0] * c252[2] + r[4][1]);   float vr3 = (r[6][1] * c252[2] + r[4][3]);   r[4][1] = vr1;   r[4][2] = vr2;   r[4][3] = vr3; }
{   float vr1 = (r[4][2] * c252[2] + r[5][0]);   float vr2 = (r[4][1] * c252[2] + r[5][1]);   float vr3 = (r[4][3] * c252[2] + r[5][3]);   r[4][1] = vr1;   r[4][2] = vr2;   r[4][3] = vr3; }
{   float vr1 = (r[4][1] * c255[0]);   float vr2 = (r[4][2] * c255[1]);   float vr3 = (r[4][3] * c255[2]);   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3; }
{   float vr1 = __builtin_floorf(r[5][2]);   r[4][1] = vr1; }
{   float vr0 = (r[4][1] * c255[0]);   r[5][0] = vr0; }
{   float vr1 = (r[5][0] - __builtin_floorf(r[5][0]));   float vr2 = (r[5][1] - __builtin_floorf(r[5][1]));   r[4][1] = vr1;   r[4][2] = vr2; }
{   float vr1 = (r[4][2] * c251[0]);   float vr2 = (r[4][1] * c251[0]);   const float sr = __builtin_floorf(r[5][3]); prevScalar = sr;   r[4][1] = vr1;   r[4][2] = vr2;   r[4][3] = sr; }
r[21][1] = tap[0][0][0];
r[21][2] = tap[0][0][1];
r[21][3] = tap[0][0][2];
r[8][0] = tap[2][0][0];
r[8][1] = tap[2][0][1];
r[8][2] = tap[2][0][2];
r[20][0] = tap[2][1][0];
r[20][1] = tap[2][1][1];
r[20][2] = tap[2][1][2];
r[7][0] = tap[0][1][0];
r[7][1] = tap[0][1][1];
r[7][3] = tap[0][1][2];
r[19][0] = tap[0][2][0];
r[19][1] = tap[0][2][1];
r[19][2] = tap[0][2][2];
r[5][0] = tap[2][2][0];
r[5][1] = tap[2][2][1];
r[5][2] = tap[2][2][2];
r[18][0] = tap[0][3][0];
r[18][1] = tap[0][3][1];
r[18][2] = tap[0][3][2];
r[17][0] = tap[2][3][0];
r[17][1] = tap[2][3][1];
r[17][2] = tap[2][3][2];
r[16][0] = tap[1][2][0];
r[16][1] = tap[1][2][1];
r[16][2] = tap[1][2][2];
r[6][0] = tap[3][2][0];
r[6][1] = tap[3][2][1];
r[6][2] = tap[3][2][2];
r[15][0] = tap[1][3][0];
r[15][1] = tap[1][3][1];
r[15][2] = tap[1][3][2];
r[14][0] = tap[3][3][0];
r[14][1] = tap[3][3][1];
r[14][2] = tap[3][3][2];
r[13][0] = tap[1][0][0];
r[13][1] = tap[1][0][1];
r[13][2] = tap[1][0][2];
r[9][0] = tap[3][0][0];
r[9][1] = tap[3][0][1];
r[9][2] = tap[3][0][2];
r[12][0] = tap[1][1][0];
r[12][1] = tap[1][1][1];
r[12][2] = tap[1][1][2];
r[10][0] = tap[3][1][0];
r[10][1] = tap[3][1][1];
r[10][2] = tap[3][1][2];
{   float vr2 = (r[3][2] * c253[1]);   const float sr = (c253[1] * r[1][0]); prevScalar = sr;   r[2][2] = vr2;   r[2][0] = sr; }
{   float vr0 = (r[10][0] + (-r[1][0]));   float vr1 = (r[10][1] + (-r[1][3]));   float vr2 = (r[10][2] + (-r[1][2]));   const float sr = (c253[1] * r[1][2]); prevScalar = sr;   r[11][0] = vr0;   r[11][1] = vr1;   r[11][2] = vr2;   r[10][2] = sr; }
{   float vr1 = (r[9][0] + (-r[1][0]));   float vr2 = (r[9][1] + (-r[1][3]));   float vr3 = (r[9][2] + (-r[1][2]));   const float sr = (c253[0] * r[1][3]); prevScalar = sr;   r[9][1] = vr1;   r[9][2] = vr2;   r[9][3] = vr3;   r[10][0] = sr; }
{   float vr0 = (r[13][0] + (-r[1][0]));   float vr1 = (r[13][1] + (-r[1][3]));   float vr2 = (r[13][2] + (-r[1][2]));   const float sr = (c253[0] * r[3][1]); prevScalar = sr;   r[13][0] = vr0;   r[13][1] = vr1;   r[13][2] = vr2;   r[10][1] = sr; }
{   float vr0 = (r[14][0] + (-r[1][0]));   float vr1 = (r[14][1] + (-r[1][3]));   float vr2 = (r[14][2] + (-r[1][2]));   const float sr = r[12][0]; prevScalar = sr;   r[14][0] = vr0;   r[14][1] = vr1;   r[14][2] = vr2; }
{   float vr1 = (r[6][0] + (-r[1][0]));   float vr2 = (r[6][1] + (-r[1][3]));   float vr3 = (r[6][2] + (-r[1][2]));   const float sr = ((-r[1][0]) + prevScalar); prevScalar = sr;   r[6][1] = vr1;   r[6][2] = vr2;   r[6][3] = vr3;   r[12][0] = sr; }
{   float vr0 = (r[16][0] + (-r[1][0]));   float vr1 = (r[16][1] + (-r[1][3]));   float vr2 = (r[16][2] + (-r[1][2]));   const float sr = r[15][0]; prevScalar = sr;   r[16][0] = vr0;   r[16][1] = vr1;   r[16][2] = vr2; }
{   float vr0 = (r[17][0] + (-r[1][0]));   float vr1 = (r[17][1] + (-r[1][3]));   float vr2 = (r[17][2] + (-r[1][2]));   const float sr = ((-r[1][0]) + prevScalar); prevScalar = sr;   r[17][0] = vr0;   r[17][1] = vr1;   r[17][2] = vr2;   r[15][0] = sr; }
{   float vr1 = (r[5][0] + (-r[1][0]));   float vr2 = (r[5][1] + (-r[1][3]));   float vr3 = (r[5][2] + (-r[1][2]));   const float sr = r[18][0]; prevScalar = sr;   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3; }
{   float vr0 = (r[19][0] + (-r[1][0]));   float vr1 = (r[19][1] + (-r[1][3]));   float vr2 = (r[19][2] + (-r[1][2]));   const float sr = ((-r[1][0]) + prevScalar); prevScalar = sr;   r[19][0] = vr0;   r[19][1] = vr1;   r[19][2] = vr2;   r[18][0] = sr; }
{   float vr0 = (r[20][0] + (-r[1][0]));   float vr1 = (r[20][1] + (-r[1][3]));   float vr2 = (r[20][2] + (-r[1][2]));   const float sr = r[7][0]; prevScalar = sr;   r[20][0] = vr0;   r[20][1] = vr1;   r[20][2] = vr2; }
{   float vr1 = (r[8][0] + (-r[1][0]));   float vr2 = (r[8][1] + (-r[1][3]));   float vr3 = (r[8][2] + (-r[1][2]));   const float sr = ((-r[1][0]) + prevScalar); prevScalar = sr;   r[8][1] = vr1;   r[8][2] = vr2;   r[8][3] = vr3;   r[21][0] = sr; }
{   float vr0 = (r[21][1] + (-r[1][0]));   float vr1 = (r[21][2] + (-r[1][3]));   float vr2 = (r[21][3] + (-r[1][2]));   const float sr = r[7][1]; prevScalar = sr;   r[22][0] = vr0;   r[22][1] = vr1;   r[22][2] = vr2; }
{   float vr0 = ((-r[1][0]) + r[3][2]);   float vr1 = ((-r[1][3]) + r[3][1]);   float vr2 = ((-r[1][2]) + r[3][3]);   const float sr = ((-r[1][3]) + prevScalar); prevScalar = sr;   r[7][0] = vr0;   r[7][1] = vr1;   r[7][2] = vr2;   r[21][1] = sr; }
{   const float vd = r[22][2]*r[7][2] + r[22][0]*r[7][0] + r[22][1]*r[7][1];   float vr0 = vd;   const float sr = r[7][3]; prevScalar = sr;   r[8][0] = vr0; }
{   const float vd = r[8][3]*r[7][2] + r[8][1]*r[7][0] + r[8][2]*r[7][1];   float vr1 = vd;   const float sr = ((-r[1][2]) + prevScalar); prevScalar = sr;   r[8][1] = vr1;   r[21][2] = sr; }
{   const float vd = r[21][2]*r[7][2] + r[21][0]*r[7][0] + r[21][1]*r[7][1];   float vr2 = vd;   const float sr = r[18][1]; prevScalar = sr;   r[8][2] = vr2; }
{   const float vd = r[20][2]*r[7][2] + r[20][0]*r[7][0] + r[20][1]*r[7][1];   float vr3 = vd;   const float sr = ((-r[1][3]) + prevScalar); prevScalar = sr;   r[8][3] = vr3;   r[18][1] = sr; }
{   const float vd = r[19][2]*r[7][2] + r[19][0]*r[7][0] + r[19][1]*r[7][1];   float vr0 = vd;   const float sr = r[18][2]; prevScalar = sr;   r[5][0] = vr0; }
{   const float vd = r[5][3]*r[7][2] + r[5][1]*r[7][0] + r[5][2]*r[7][1];   float vr1 = vd;   const float sr = ((-r[1][2]) + prevScalar); prevScalar = sr;   r[5][1] = vr1;   r[18][2] = sr; }
{   const float vd = r[18][2]*r[7][2] + r[18][0]*r[7][0] + r[18][1]*r[7][1];   float vr2 = vd;   const float sr = r[15][1]; prevScalar = sr;   r[5][2] = vr2; }
{   const float vd = r[17][2]*r[7][2] + r[17][0]*r[7][0] + r[17][1]*r[7][1];   float vr3 = vd;   const float sr = ((-r[1][3]) + prevScalar); prevScalar = sr;   r[5][3] = vr3;   r[15][1] = sr; }
{   const float vd = r[16][2]*r[7][2] + r[16][0]*r[7][0] + r[16][1]*r[7][1];   float vr0 = vd;   const float sr = r[15][2]; prevScalar = sr;   r[6][0] = vr0; }
{   const float vd = r[6][3]*r[7][2] + r[6][1]*r[7][0] + r[6][2]*r[7][1];   float vr1 = vd;   const float sr = ((-r[1][2]) + prevScalar); prevScalar = sr;   r[6][1] = vr1;   r[15][2] = sr; }
{   const float vd = r[15][2]*r[7][2] + r[15][0]*r[7][0] + r[15][1]*r[7][1];   float vr2 = vd;   const float sr = r[12][1]; prevScalar = sr;   r[6][2] = vr2; }
{   const float vd = r[14][2]*r[7][2] + r[14][0]*r[7][0] + r[14][1]*r[7][1];   float vr3 = vd;   const float sr = ((-r[1][3]) + prevScalar); prevScalar = sr;   r[6][3] = vr3;   r[12][1] = sr; }
{   const float vd = r[13][2]*r[7][2] + r[13][0]*r[7][0] + r[13][1]*r[7][1];   float vr0 = vd;   const float sr = r[12][2]; prevScalar = sr;   r[9][0] = vr0; }
{   const float vd = r[9][3]*r[7][2] + r[9][1]*r[7][0] + r[9][2]*r[7][1];   float vr1 = vd;   const float sr = ((-r[1][2]) + prevScalar); prevScalar = sr;   r[9][1] = vr1;   r[12][2] = sr; }
{   const float vd = r[12][2]*r[7][2] + r[12][0]*r[7][0] + r[12][1]*r[7][1];   float vr2 = vd;   const float sr = (c253[1] * r[3][3]); prevScalar = sr;   r[9][2] = vr2;   r[10][3] = sr; }
{   const float vd = r[11][2]*r[7][2] + r[11][0]*r[7][0] + r[11][1]*r[7][1];   float vr3 = vd;   const float sr = (c255[1] + r[2][0]); prevScalar = sr;   r[9][3] = vr3;   r[1][0] = sr; }
{   const float vd = r[7][2]*r[7][2] + r[7][0]*r[7][0] + r[7][1]*r[7][1];   float vr1 = vd;   const float sr = (c255[1] + r[2][2]); prevScalar = sr;   r[0][1] = vr1;   r[1][1] = sr; }
{   float vr0 = __builtin_floorf(r[1][0]);   float vr1 = __builtin_floorf(r[1][1]);   const float sr = ((r[0][1] != 0.0f) ? (1.0f / r[0][1]) : 0.0f); prevScalar = sr;   r[7][0] = vr0;   r[7][1] = vr1;   r[0][1] = sr; }
{   float vr0 = (r[10][2] + c255[1]);   float vr1 = (r[10][3] + c255[1]);   float vr2 = (r[10][0] + c255[1]);   float vr3 = (r[10][1] + c255[1]);   const float sr = (c252[0] * r[0][1]); prevScalar = sr;   r[2][0] = vr0;   r[2][1] = vr1;   r[2][2] = vr2;   r[2][3] = vr3;   r[3][0] = sr; }
{   float vr0 = (r[3][0] * r[9][0]);   float vr1 = (r[3][0] * r[9][1]);   float vr2 = (r[3][0] * r[9][2]);   float vr3 = (r[3][0] * r[9][3]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = (r[3][0] * r[6][0]);   float vr1 = (r[3][0] * r[6][1]);   float vr2 = (r[3][0] * r[6][2]);   float vr3 = (r[3][0] * r[6][3]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2;   r[6][3] = vr3; }
{   float vr0 = (r[3][0] * r[5][0]);   float vr1 = (r[3][0] * r[5][1]);   float vr2 = (r[3][0] * r[5][2]);   float vr3 = (r[3][0] * r[5][3]);   r[5][0] = vr0;   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3; }
{   float vr0 = (r[3][0] * r[8][0]);   float vr1 = (r[3][0] * r[8][1]);   float vr2 = (r[3][0] * r[8][2]);   float vr3 = (r[3][0] * r[8][3]);   r[3][0] = vr0;   r[3][1] = vr1;   r[3][2] = vr2;   r[3][3] = vr3; }
{   float vr0 = (r[3][0] + c255[1]);   float vr1 = (r[3][1] + c255[1]);   float vr2 = (r[3][2] + c255[1]);   float vr3 = (r[3][3] + c255[1]);   r[12][0] = vr0;   r[12][1] = vr1;   r[12][2] = vr2;   r[12][3] = vr3; }
{   float vr0 = (r[5][0] + c255[1]);   float vr1 = (r[5][1] + c255[1]);   float vr2 = (r[5][2] + c255[1]);   float vr3 = (r[5][3] + c255[1]);   const float sr = __builtin_floorf(r[2][0]); prevScalar = sr;   r[13][0] = vr0;   r[13][1] = vr1;   r[13][2] = vr2;   r[13][3] = vr3;   r[2][0] = sr; }
{   float vr0 = (r[6][0] + c255[1]);   float vr1 = (r[6][1] + c255[1]);   float vr2 = (r[6][2] + c255[1]);   float vr3 = (r[6][3] + c255[1]);   const float sr = __builtin_floorf(r[2][1]); prevScalar = sr;   r[14][0] = vr0;   r[14][1] = vr1;   r[14][2] = vr2;   r[14][3] = vr3;   r[2][1] = sr; }
{   float vr0 = (r[1][0] + c255[1]);   float vr1 = (r[1][1] + c255[1]);   float vr2 = (r[1][2] + c255[1]);   float vr3 = (r[1][3] + c255[1]);   const float sr = __builtin_floorf(r[14][0]); prevScalar = sr;   r[15][0] = vr0;   r[15][1] = vr1;   r[15][2] = vr2;   r[15][3] = vr3;   r[8][0] = sr; }
{   float vr0 = __builtin_floorf(r[15][0]);   float vr1 = __builtin_floorf(r[15][1]);   float vr2 = __builtin_floorf(r[15][2]);   float vr3 = __builtin_floorf(r[15][3]);   const float sr = __builtin_floorf(r[14][1]); prevScalar = sr;   r[9][0] = vr0;   r[9][1] = vr1;   r[9][2] = vr2;   r[9][3] = vr3;   r[8][1] = sr; }
{   float vr0 = __builtin_floorf(r[13][0]);   float vr1 = __builtin_floorf(r[13][1]);   float vr2 = __builtin_floorf(r[13][2]);   float vr3 = __builtin_floorf(r[13][3]);   const float sr = __builtin_floorf(r[14][2]); prevScalar = sr;   r[10][0] = vr0;   r[10][1] = vr1;   r[10][2] = vr2;   r[10][3] = vr3;   r[8][2] = sr; }
{   float vr0 = __builtin_floorf(r[12][0]);   float vr1 = __builtin_floorf(r[12][1]);   float vr2 = __builtin_floorf(r[12][2]);   float vr3 = __builtin_floorf(r[12][3]);   const float sr = __builtin_floorf(r[14][3]); prevScalar = sr;   r[11][0] = vr0;   r[11][1] = vr1;   r[11][2] = vr2;   r[11][3] = vr3;   r[8][3] = sr; }
{   float vr0 = (r[12][0] - __builtin_floorf(r[12][0]));   float vr1 = (r[12][1] - __builtin_floorf(r[12][1]));   float vr2 = (r[12][2] - __builtin_floorf(r[12][2]));   float vr3 = (r[12][3] - __builtin_floorf(r[12][3]));   const float sr = (r[13][0] - __builtin_floorf(r[13][0])); prevScalar = sr;   r[12][0] = vr0;   r[12][1] = vr1;   r[12][2] = vr2;   r[12][3] = vr3;   r[13][0] = sr; }
{   float vr0 = (r[15][0] - __builtin_floorf(r[15][0]));   float vr1 = (r[15][1] - __builtin_floorf(r[15][1]));   float vr2 = (r[15][2] - __builtin_floorf(r[15][2]));   float vr3 = (r[15][3] - __builtin_floorf(r[15][3]));   const float sr = (r[13][1] - __builtin_floorf(r[13][1])); prevScalar = sr;   r[17][0] = vr0;   r[17][1] = vr1;   r[17][2] = vr2;   r[17][3] = vr3;   r[13][1] = sr; }
{   float vr0 = (r[14][0] - __builtin_floorf(r[14][0]));   float vr1 = (r[14][1] - __builtin_floorf(r[14][1]));   float vr2 = (r[14][2] - __builtin_floorf(r[14][2]));   float vr3 = (r[14][3] - __builtin_floorf(r[14][3]));   const float sr = (r[13][2] - __builtin_floorf(r[13][2])); prevScalar = sr;   r[14][0] = vr0;   r[14][1] = vr1;   r[14][2] = vr2;   r[14][3] = vr3;   r[13][2] = sr; }
{   float vr0 = ((-r[14][0]) + c251[1]);   float vr1 = ((-r[14][1]) + c251[1]);   float vr2 = ((-r[14][2]) + c251[1]);   float vr3 = ((-r[14][3]) + c251[1]);   const float sr = (r[13][3] - __builtin_floorf(r[13][3])); prevScalar = sr;   r[16][0] = vr0;   r[16][1] = vr1;   r[16][2] = vr2;   r[16][3] = vr3;   r[13][3] = sr; }
{   float vr0 = ((-r[13][0]) + c251[1]);   float vr1 = ((-r[13][1]) + c251[1]);   float vr2 = ((-r[13][2]) + c251[1]);   float vr3 = ((-r[13][3]) + c251[1]);   const float sr = (-r[17][0]); prevScalar = sr;   r[18][0] = vr0;   r[18][1] = vr1;   r[18][2] = vr2;   r[18][3] = vr3; }
{   float vr0 = ((-r[12][0]) + c251[1]);   float vr1 = ((-r[12][1]) + c251[1]);   float vr2 = ((-r[12][2]) + c251[1]);   float vr3 = ((-r[12][3]) + c251[1]);   const float sr = (c251[1] + prevScalar); prevScalar = sr;   r[19][0] = vr0;   r[19][1] = vr1;   r[19][2] = vr2;   r[19][3] = vr3;   r[17][0] = sr; }
{   float vr0 = ((r[11][0] == c252[0]) ? 1.0f : 0.0f);   float vr1 = ((r[11][1] == c252[0]) ? 1.0f : 0.0f);   float vr2 = ((r[11][2] == c252[0]) ? 1.0f : 0.0f);   float vr3 = ((r[11][3] == c252[0]) ? 1.0f : 0.0f);   const float sr = (-r[17][1]); prevScalar = sr;   r[12][0] = vr0;   r[12][1] = vr1;   r[12][2] = vr2;   r[12][3] = vr3; }
{   float vr0 = ((r[10][0] == c252[0]) ? 1.0f : 0.0f);   float vr1 = ((r[10][1] == c252[0]) ? 1.0f : 0.0f);   float vr2 = ((r[10][2] == c252[0]) ? 1.0f : 0.0f);   float vr3 = ((r[10][3] == c252[0]) ? 1.0f : 0.0f);   const float sr = (c251[1] + prevScalar); prevScalar = sr;   r[13][0] = vr0;   r[13][1] = vr1;   r[13][2] = vr2;   r[13][3] = vr3;   r[17][1] = sr; }
{   float vr0 = ((r[9][0] == c252[0]) ? 1.0f : 0.0f);   float vr1 = ((r[9][1] == c252[0]) ? 1.0f : 0.0f);   float vr2 = ((r[9][2] == c252[0]) ? 1.0f : 0.0f);   float vr3 = ((r[9][3] == c252[0]) ? 1.0f : 0.0f);   const float sr = (-r[17][2]); prevScalar = sr;   r[14][0] = vr0;   r[14][1] = vr1;   r[14][2] = vr2;   r[14][3] = vr3; }
{   float vr0 = ((r[8][0] == c252[0]) ? 1.0f : 0.0f);   float vr1 = ((r[8][1] == c252[0]) ? 1.0f : 0.0f);   float vr2 = ((r[8][2] == c252[0]) ? 1.0f : 0.0f);   float vr3 = ((r[8][3] == c252[0]) ? 1.0f : 0.0f);   const float sr = (c251[1] + prevScalar); prevScalar = sr;   r[15][0] = vr0;   r[15][1] = vr1;   r[15][2] = vr2;   r[15][3] = vr3;   r[17][2] = sr; }
{   float vr0 = (r[19][0] + r[3][0]);   float vr1 = (r[19][1] + r[3][1]);   float vr2 = (r[19][2] + r[3][2]);   float vr3 = (r[19][3] + r[3][3]);   const float sr = (-r[17][3]); prevScalar = sr;   r[3][0] = vr0;   r[3][1] = vr1;   r[3][2] = vr2;   r[3][3] = vr3; }
{   float vr0 = (r[18][0] + r[5][0]);   float vr1 = (r[18][1] + r[5][1]);   float vr2 = (r[18][2] + r[5][2]);   float vr3 = (r[18][3] + r[5][3]);   const float sr = (c251[1] + prevScalar); prevScalar = sr;   r[5][0] = vr0;   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3;   r[17][3] = sr; }
{   float vr0 = (r[17][0] + r[1][0]);   float vr1 = (r[17][1] + r[1][1]);   float vr2 = (r[17][2] + r[1][2]);   float vr3 = (r[17][3] + r[1][3]);   const float sr = __builtin_floorf(r[2][2]); prevScalar = sr;   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3;   r[2][2] = sr; }
{   float vr0 = (r[16][0] + r[6][0]);   float vr1 = (r[16][1] + r[6][1]);   float vr2 = (r[16][2] + r[6][2]);   float vr3 = (r[16][3] + r[6][3]);   const float sr = __builtin_floorf(r[2][3]); prevScalar = sr;   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2;   r[6][3] = vr3;   r[2][3] = sr; }
{   float vr0 = ((r[15][0] > 0.0f) ? c254[3] : r[6][0]);   float vr1 = ((r[15][1] > 0.0f) ? c254[3] : r[6][1]);   float vr2 = ((r[15][2] > 0.0f) ? c254[3] : r[6][2]);   float vr3 = ((r[15][3] > 0.0f) ? c254[3] : r[6][3]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2;   r[6][3] = vr3; }
{   float vr0 = ((r[14][0] > 0.0f) ? c254[3] : r[1][0]);   float vr1 = ((r[14][1] > 0.0f) ? c254[3] : r[1][1]);   float vr2 = ((r[14][2] > 0.0f) ? c254[3] : r[1][2]);   float vr3 = ((r[14][3] > 0.0f) ? c254[3] : r[1][3]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[13][0] > 0.0f) ? c254[3] : r[5][0]);   float vr1 = ((r[13][1] > 0.0f) ? c254[3] : r[5][1]);   float vr2 = ((r[13][2] > 0.0f) ? c254[3] : r[5][2]);   float vr3 = ((r[13][3] > 0.0f) ? c254[3] : r[5][3]);   r[5][0] = vr0;   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3; }
{   float vr0 = ((r[12][0] > 0.0f) ? c254[3] : r[3][0]);   float vr1 = ((r[12][1] > 0.0f) ? c254[3] : r[3][1]);   float vr2 = ((r[12][2] > 0.0f) ? c254[3] : r[3][2]);   float vr3 = ((r[12][3] > 0.0f) ? c254[3] : r[3][3]);   r[3][0] = vr0;   r[3][1] = vr1;   r[3][2] = vr2;   r[3][3] = vr3; }
{   float vr0 = ((r[11][0] == 0.0f) ? c254[2] : r[3][0]);   float vr1 = ((r[11][1] == 0.0f) ? c254[2] : r[3][1]);   float vr2 = ((r[11][2] == 0.0f) ? c254[2] : r[3][2]);   float vr3 = ((r[11][3] == 0.0f) ? c254[2] : r[3][3]);   r[3][0] = vr0;   r[3][1] = vr1;   r[3][2] = vr2;   r[3][3] = vr3; }
{   float vr0 = ((r[10][0] == 0.0f) ? c254[2] : r[5][0]);   float vr1 = ((r[10][1] == 0.0f) ? c254[2] : r[5][1]);   float vr2 = ((r[10][2] == 0.0f) ? c254[2] : r[5][2]);   float vr3 = ((r[10][3] == 0.0f) ? c254[2] : r[5][3]);   r[5][0] = vr0;   r[5][1] = vr1;   r[5][2] = vr2;   r[5][3] = vr3; }
{   float vr0 = ((r[9][0] == 0.0f) ? c254[2] : r[1][0]);   float vr1 = ((r[9][1] == 0.0f) ? c254[2] : r[1][1]);   float vr2 = ((r[9][2] == 0.0f) ? c254[2] : r[1][2]);   float vr3 = ((r[9][3] == 0.0f) ? c254[2] : r[1][3]);   r[1][0] = vr0;   r[1][1] = vr1;   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = ((r[8][0] == 0.0f) ? c254[2] : r[6][0]);   float vr1 = ((r[8][1] == 0.0f) ? c254[2] : r[6][1]);   float vr2 = ((r[8][2] == 0.0f) ? c254[2] : r[6][2]);   float vr3 = ((r[8][3] == 0.0f) ? c254[2] : r[6][3]);   r[6][0] = vr0;   r[6][1] = vr1;   r[6][2] = vr2;   r[6][3] = vr3; }
{   float vr2 = (r[6][2] * c254[1] + r[6][0]);   float vr3 = (r[6][3] * c254[1] + r[6][1]);   r[7][2] = vr2;   r[7][3] = vr3; }
{   float vr0 = (r[7][0] * c253[2] + r[2][2]);   float vr1 = (r[7][1] * c253[2] + r[2][3]);   r[6][0] = vr0;   r[6][1] = vr1; }
{   float vr2 = (r[7][2] * c253[3] + r[1][2]);   float vr3 = (r[7][3] * c253[3] + r[1][3]);   r[6][2] = vr2;   r[6][3] = vr3; }
{   float vr2 = (r[6][2] * c254[1] + r[1][0]);   float vr3 = (r[6][3] * c254[1] + r[1][1]);   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr0 = (r[6][0] * c254[0] + r[2][0]);   float vr1 = (r[6][1] * c254[0] + r[2][1]);   r[1][0] = vr0;   r[1][1] = vr1; }
{   float vr0 = ((r[1][0] == r[1][1]) ? 1.0f : 0.0f);   r[2][0] = vr0; }
{   float vr2 = (r[1][2] * c254[1] + r[5][2]);   float vr3 = (r[1][3] * c254[1] + r[5][3]);   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr2 = (r[1][2] * c254[1] + r[5][0]);   float vr3 = (r[1][3] * c254[1] + r[5][1]);   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr2 = (r[1][2] * c254[1] + r[3][2]);   float vr3 = (r[1][3] * c254[1] + r[3][3]);   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr2 = (r[1][2] * c254[1] + r[3][0]);   float vr3 = (r[1][3] * c254[1] + r[3][1]);   r[1][2] = vr2;   r[1][3] = vr3; }
{   float vr2 = ((r[2][0] == 0.0f) ? r[1][2] : c254[2]);   float vr3 = ((r[2][0] == 0.0f) ? r[1][3] : c254[2]);   r[1][2] = vr2;   r[1][3] = vr3; }
r[0][0] = sampleSlot1R(r[0][2], r[0][3]);
{   float vr1 = __builtin_floorf(r[0][3]);   float vr2 = __builtin_floorf(r[0][2]);   r[0][1] = vr1;   r[0][2] = vr2; }
{   const float vd = r[0][2]*c0[0] + r[0][1]*c0[1] + r[0][0];   float vr0 = vd;   r[0][0] = vr0; }
{   const float sr = (r[0][0] + r[0][0]); prevScalar = sr;   r[0][0] = sr; }
{   float vr0 = (r[0][0] * c254[2] + c1[0]);   float vr1 = (r[0][0] * c254[3] + c1[1]);   float vr2 = (r[0][0] * c254[2] + c1[2]);   float vr3 = (r[0][0] * c254[2] + c1[3]);   eA[0] = vr0;   eA[1] = vr1;   eA[2] = vr2;   eA[3] = vr3; }
{   float vr0 = r[4][0];   float vr1 = r[4][1];   float vr2 = r[4][2];   float vr3 = r[4][3];   eM[0][0] = vr0;   eM[0][1] = vr1;   eM[0][2] = vr2;   eM[0][3] = vr3; }
{   float vr0 = r[1][0];   float vr1 = r[1][1];   float vr2 = r[1][2];   float vr3 = r[1][3];   eM[1][0] = vr0;   eM[1][1] = vr1;   eM[1][2] = vr2;   eM[1][3] = vr3; }
}
#undef BF3_FAST_MEMEXP_TARGET
