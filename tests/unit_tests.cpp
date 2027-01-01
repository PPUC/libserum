// Unit tests for libserum's v2 render path.
//
// See README.md in this directory: this is the one TU that includes the
// implementation, so the static internals are reachable.

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "serum-decode.cpp"
#ifdef SERUM_ACCEL_REFERENCE_IN_TEST_TU
#include "serum-accel-ref.cpp"
#endif

// ---------------------------------------------------------------------------
// A very small harness. No dependency, no discovery magic: a test is a function
// in the table at the bottom of the file.
// ---------------------------------------------------------------------------

static int g_checks = 0;
static int g_failures = 0;
static const char* g_currentTest = "";

static void Fail(const char* file, int line, const char* fmt, ...) {
  ++g_failures;
  fprintf(stderr, "  FAIL %s\n    %s:%d\n    ", g_currentTest, file, line);
  va_list args;
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
}

#define CHECK(cond)                                               \
  do {                                                            \
    ++g_checks;                                                   \
    if (!(cond)) Fail(__FILE__, __LINE__, "expected: %s", #cond); \
  } while (0)

#define CHECK_EQ(actual, expected)                                       \
  do {                                                                   \
    ++g_checks;                                                          \
    const long long a_ = (long long)(actual);                            \
    const long long e_ = (long long)(expected);                          \
    if (a_ != e_)                                                        \
      Fail(__FILE__, __LINE__, "%s == %s: got %lld, want %lld", #actual, \
           #expected, a_, e_);                                           \
  } while (0)

// ---------------------------------------------------------------------------
// Synthetic frame setup.
//
// AllocateFrameWorkBuffers() is the same function both load paths call, so a
// buffer added there is automatically present here too.
// ---------------------------------------------------------------------------

static const uint32_t kW = 32;  // narrow frames keep the expectations readable
static const uint32_t kH = 16;

static std::vector<uint8_t> g_rom;

static void SetUpFrame(uint32_t w = kW, uint32_t h = kH) {
  Serum_free();
  g_serumData.SerumVersion = SERUM_V2;
  g_serumData.fwidth = w;
  g_serumData.fheight = h;
  g_serumData.fwidth_extra = w * 2;
  g_serumData.fheight_extra = h * 2;
  g_serumData.nframes = 4;
  g_serumData.nocolors = 16;
  CHECK(AllocateFrameWorkBuffers());

  mySerum.width32 = w;
  mySerum.width64 = w * 2;
  allocatedPlaneWidth64 = w * 2;
  mySerum.frame32 = (uint16_t*)calloc((size_t)w * h, sizeof(uint16_t));
  mySerum.frame64 = (uint16_t*)calloc((size_t)w * h * 4, sizeof(uint16_t));
  mySerum.rotationsinframe32 =
      (uint16_t*)calloc((size_t)w * h * 2, sizeof(uint16_t));
  mySerum.rotationsinframe64 =
      (uint16_t*)calloc((size_t)w * h * 8, sizeof(uint16_t));

  g_rom.assign((size_t)w * h, 0);
  romFrameForUpscale = g_rom.data();
  runtimeScalingAlgorithm = SERUM_SCALING_SCALE2X;
  shadowOffsetModeRuntime = SERUM_SHADOW_OFFSET_NATIVE;
  upscaleExtraFromOriginal = true;
  originalPlaneRequestedByCaller = true;
  // Both branches of the loader guarantee these are long enough to index with
  // every dyna set, because the render path reads all of them whether the
  // colorization set any or not -- an element that was never set reads back as
  // the no-data buffer, and that buffer is only as long as it was reserved.
  // Without this the fixture is shorter than a real load and the shadow pass
  // reads past it; see the reserve() calls in ReadV2Blocks().
  g_serumData.dynashadowsdir.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
  g_serumData.dynashadowscol.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
  g_serumData.dynashadowsdir_extra.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
  g_serumData.dynashadowscol_extra.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
  memset(hdDynaLayerMap, 0, (size_t)w * h * 4);
  memset(sdDynaLayerMap, 0, (size_t)w * h);
  memset(scaledLayerCoverage, 1, (size_t)w * h);  // the layer owns everything
  scaledLayerHasCoverage = true;
  separatorMaskValid = false;
  extraPlaneIsDerived = false;
  mySerum.flags = 0;
}

static void TearDownFrame(void) {
  romFrameForUpscale = NULL;
  Serum_free();
}

// Paint one source pixel: ROM shade and output colour together, since every
// rule in the upscale reads both.
static void Px(uint32_t x, uint32_t y, uint8_t shade, uint16_t colour) {
  g_rom[(size_t)y * g_serumData.fwidth + x] = shade;
  mySerum.frame32[(size_t)y * g_serumData.fwidth + x] = colour;
}

static uint16_t Hd(uint32_t x, uint32_t y) {
  return mySerum.frame64[(size_t)y * (g_serumData.fwidth * 2) + x];
}

// How many of a source pixel's four destination pixels kept its own colour.
static int QuadrantsKept(uint32_t sx, uint32_t sy) {
  const uint16_t want = mySerum.frame32[(size_t)sy * g_serumData.fwidth + sx];
  int n = 0;
  for (uint32_t dy = 0; dy < 2; ++dy)
    for (uint32_t dx = 0; dx < 2; ++dx)
      if (Hd(sx * 2 + dx, sy * 2 + dy) == want) ++n;
  return n;
}

// ---------------------------------------------------------------------------
// Scale2xPreserve: which corners may be rounded away
// ---------------------------------------------------------------------------

// a424478. This is spagb_100's "SUPER JACKPOT" line: five-pixel text whose top
// arm sits one row under a solid band of artwork. For the quadrant Scale2x
// wants to chip, the three source pixels behind it are the rest of the arm and
// two pixels of that band -- all lit, so a corner test that asks only whether
// they are lit calls this a solid corner and lets the arm erode. It is lit, but
// it is not the glyph: the shades differ, which is what the test compares.
static void Test_ThinArmUnderLitBandIsKept(void) {
  SetUpFrame();
  const uint16_t kArt = 0x0400, kText = 0x7fff;
  const uint32_t band = 5, arm = 6, ax = 6;
  for (uint32_t x = 0; x < kW; ++x) Px(x, band, 3, kArt);
  // A one-pixel-tall arm of four pixels, nothing above it but the band and
  // nothing below it: every pixel of it is a corner.
  for (uint32_t i = 0; i < 4; ++i) Px(ax + i, arm, 15, kText);
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);

  for (uint32_t i = 0; i < 4; ++i) {
    ++g_checks;
    if (QuadrantsKept(ax + i, arm) != 4)
      Fail(__FILE__, __LINE__, "arm pixel %u kept %d of 4 quadrants", i,
           QuadrantsKept(ax + i, arm));
  }
  TearDownFrame();
}

// The band itself is ordinary artwork and keeps being scaled as artwork: the
// rule above must not turn into blanket protection for everything.
static void Test_LitBandStillScalesAsArtwork(void) {
  SetUpFrame();
  const uint16_t kArt = 0x0400;
  for (uint32_t x = 4; x < 12; ++x)
    for (uint32_t y = 4; y < 8; ++y) Px(x, y, 3, kArt);
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  CHECK_EQ(QuadrantsKept(4, 4), 3);  // the block's corner rounds
  CHECK_EQ(QuadrantsKept(11, 7), 3);
  CHECK_EQ(QuadrantsKept(7, 5), 4);  // its interior does not
  TearDownFrame();
}

// 84330ef. A glyph two pixels thick has its outer corner rounded, the way
// reference Scale2x would and the way the font's own chamfer already looks.
static void Test_SolidCornerIsRounded(void) {
  SetUpFrame();
  const uint16_t kGlyph = 0xffff;
  for (uint32_t y = 4; y < 12; ++y)
    for (uint32_t x = 4; x < 12; ++x) Px(x, y, 15, kGlyph);
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);

  // The block's four outer corners each lose exactly the quadrant pointing
  // away from it, and nothing else.
  CHECK_EQ(QuadrantsKept(4, 4), 3);
  CHECK_EQ(QuadrantsKept(11, 4), 3);
  CHECK_EQ(QuadrantsKept(4, 11), 3);
  CHECK_EQ(QuadrantsKept(11, 11), 3);
  CHECK_EQ(Hd(8, 8), 0);             // top-left corner's outer quadrant
  CHECK_EQ(QuadrantsKept(7, 7), 4);  // an interior pixel is untouched
  TearDownFrame();
}

// The rule an earlier attempt got wrong: it asked only whether the pixel
// diagonally behind the corner was part of the glyph, which is true of any
// curve, and small letters were chipped anyway. Both orthogonal neighbours
// behind have to agree as well.
//
// A pure diagonal cannot show this -- Scale2x returns the centre unchanged the
// moment the vertical or horizontal neighbours match, so it never touches one.
// What does is a corner whose diagonal continues the glyph while the pixel
// beside it belongs to something else.
static void Test_CornerNeedsBothOrthogonalsBehind(void) {
  SetUpFrame();
  const uint16_t kArt = 0x0400, kText = 0x7fff;
  const uint32_t cx = 8, cy = 8;
  Px(cx, cy, 15, kText);          // the corner under test
  Px(cx, cy + 1, 15, kText);      // the glyph continues downwards
  Px(cx + 1, cy + 1, 15, kText);  // ...and diagonally behind the corner
  Px(cx + 1, cy, 3, kArt);        // but beside it is artwork, not glyph
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  CHECK_EQ(QuadrantsKept(cx, cy), 4);
  TearDownFrame();
}

// cabe025. The preserving decision belongs to libserum, which knows the ROM
// frame. If the selection is asked for with Scale2xPreserve, libframeutil
// answers "keep the centre" first and the corner test never runs.
static void Test_PreserveStillRoundsOnBlackBackground(void) {
  SetUpFrame();
  const uint16_t kGlyph = 0xffff;
  for (uint32_t y = 4; y < 12; ++y)
    for (uint32_t x = 4; x < 12; ++x) Px(x, y, 15, kGlyph);  // on colour 0
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  CHECK_EQ(Hd(8, 8), 0);
  CHECK_EQ(QuadrantsKept(4, 4), 3);
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// The composite writes every destination pixel
// ---------------------------------------------------------------------------

// 5b5b0f7. Where no HD content stands behind it, the composite is the only
// writer, so a pixel it skips keeps the previous frame. The frame border is
// where this bit: a selection can land outside, which stands for black.
static void Test_EveryDestinationPixelIsWritten(void) {
  SetUpFrame();
  for (uint32_t y = 0; y < kH; ++y)
    for (uint32_t x = 0; x < kW; ++x)
      Px(x, y, (uint8_t)((x + y) % 4), (uint16_t)(0x1000 + ((x * 7 + y) % 97)));
  const size_t px = (size_t)kW * kH * 4;
  for (size_t i = 0; i < px; ++i) mySerum.frame64[i] = 0xDEAD;
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  size_t unwritten = 0;
  for (size_t i = 0; i < px; ++i)
    if (mySerum.frame64[i] == 0xDEAD) ++unwritten;
  CHECK_EQ(unwritten, 0);
  TearDownFrame();
}

// Line doubling has to be exactly that: each source pixel becomes its 2x2
// block, whatever else the render path is doing.
static void Test_LineDoublingReplicates(void) {
  SetUpFrame();
  runtimeScalingAlgorithm = SERUM_SCALING_LINE_DOUBLING;
  for (uint32_t y = 0; y < kH; ++y)
    for (uint32_t x = 0; x < kW; ++x)
      Px(x, y, (uint8_t)((x * 3 + y) % 16), (uint16_t)(0x2000 + x * 31 + y));
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  for (uint32_t y = 0; y < kH; ++y)
    for (uint32_t x = 0; x < kW; ++x) CHECK_EQ(QuadrantsKept(x, y), 4);
  TearDownFrame();
}

// Where the scaled layer rounds a pixel outwards, the HD frame underneath is
// what shows -- and an author who puts a dynamic zone over artwork leaves that
// frame black across the zone's footprint, because the zone is what covers it.
// Yielding to that black puts a speck along every edge the scaler rounds.
//
// bdk_294 frame 689 draws its "30" in such a zone and the specks appeared
// around the sprite. Where the HD frame does hold content it still stands.
static void Test_LayerDoesNotYieldToHdNothing(void) {
  SetUpFrame();
  const uint32_t W = g_serumData.fwidth;
  // A zone in the middle of the frame, everything outside it unowned.
  memset(scaledLayerCoverage, 0, (size_t)W * kH);
  const uint32_t zx0 = 4, zx1 = 9, zy0 = 4, zy1 = 9;
  for (uint32_t y = zy0; y <= zy1; ++y)
    for (uint32_t x = zx0; x <= zx1; ++x) scaledLayerCoverage[y * W + x] = 1;
  // Content inside it, and a different colour all around: the scaler then has
  // a neighbour worth rounding to along the zone's edge.
  for (uint32_t y = 0; y < kH; ++y)
    for (uint32_t x = 0; x < W; ++x) {
      const bool inZone = x >= zx0 && x <= zx1 && y >= zy0 && y <= zy1;
      Px(x, y, inZone ? 15 : 3, inZone ? 0x7777 : 0x2222);
    }
  // A diagonal step on the zone's edge, which is what Scale2x rounds.
  Px(zx1, zy0, 3, 0x2222);

  // The HD pass has run and left the zone's footprint black, artwork outside.
  const auto renderHdStatics = [&]() {
    for (uint32_t y = 0; y < kH * 2; ++y)
      for (uint32_t x = 0; x < W * 2; ++x) {
        const bool inZone = (x / 2) >= zx0 && (x / 2) <= zx1 &&
                            (y / 2) >= zy0 && (y / 2) <= zy1;
        mySerum.frame64[(size_t)y * W * 2 + x] = inZone ? 0 : 0x3333;
      }
    mySerum.flags = FLAG_RETURNED_64P_FRAME_OK;
    extraPlaneIsDerived = false;  // HD content stands where the layer stops
  };

  renderHdStatics();
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  // No destination whose own source is inside the zone may be left black.
  unsigned specks = 0;
  for (uint32_t y = zy0 * 2; y <= zy1 * 2 + 1; ++y)
    for (uint32_t x = zx0 * 2; x <= zx1 * 2 + 1; ++x)
      if (mySerum.frame64[(size_t)y * W * 2 + x] == 0) ++specks;
  CHECK_EQ(specks, 0);

  // With artwork behind it instead of nothing, the layer still yields: that is
  // the boundary being rounded against what is actually drawn there.
  renderHdStatics();
  for (uint32_t y = 0; y < kH * 2; ++y)
    for (uint32_t x = 0; x < W * 2; ++x)
      if (mySerum.frame64[(size_t)y * W * 2 + x] == 0)
        mySerum.frame64[(size_t)y * W * 2 + x] = 0x5555;
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  unsigned yielded = 0;
  for (uint32_t y = zy0 * 2; y <= zy1 * 2 + 1; ++y)
    for (uint32_t x = zx0 * 2; x <= zx1 * 2 + 1; ++x)
      if (mySerum.frame64[(size_t)y * W * 2 + x] == 0x5555) ++yielded;
  CHECK(yielded > 0);
  TearDownFrame();
}

// A sprite composites its own region after the whole frame has already been
// composited, and what the frame left there is the picture from BEFORE the
// sprite drew -- on avr_200 the ROM's own white digits, under a sprite that
// replaces them with pink artwork. Yielding to that at the sprite's rounded
// edges keeps stale pixels: white specks around the corners of the glyphs.
//
// So a bounded pass paints every destination whose own source it owns, even
// where the rounding would reach outside. A whole-frame pass still yields,
// because there what stands is authored HD content rather than its own
// earlier output -- that is `upscale/no_yield_to_hd_nothing`.
static void Test_SpriteRegionIsNotLeftStale(void) {
  SetUpFrame();
  const uint32_t W = g_serumData.fwidth;
  const uint32_t zx0 = 6, zx1 = 9, zy0 = 6, zy1 = 9;
  memset(scaledLayerCoverage, 0, (size_t)W * kH);
  for (uint32_t y = zy0; y <= zy1; ++y)
    for (uint32_t x = zx0; x <= zx1; ++x) scaledLayerCoverage[y * W + x] = 1;
  for (uint32_t y = 0; y < kH; ++y)
    for (uint32_t x = 0; x < W; ++x) {
      const bool in = x >= zx0 && x <= zx1 && y >= zy0 && y <= zy1;
      Px(x, y, in ? 15 : 3, in ? 0x7777 : 0x2222);
    }
  // A diagonal step on the region's edge, so the scaler reaches outside it.
  Px(zx1, zy0, 3, 0x2222);

  // The plane already holds an earlier composite of the picture before the
  // sprite drew -- a colour that is neither black nor the sprite's.
  const uint16_t kStale = 0xffff;
  for (uint32_t y = 0; y < kH * 2; ++y)
    for (uint32_t x = 0; x < W * 2; ++x)
      mySerum.frame64[(size_t)y * W * 2 + x] = kStale;
  mySerum.flags = FLAG_RETURNED_64P_FRAME_OK;
  extraPlaneIsDerived = false;  // HD content stands where the layer stops

  const uint16_t bounds[4] = {(uint16_t)zx0, (uint16_t)zy0, (uint16_t)zx1,
                              (uint16_t)zy1};
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true, bounds);

  unsigned stale = 0;
  for (uint32_t y = zy0 * 2; y <= zy1 * 2 + 1; ++y)
    for (uint32_t x = zx0 * 2; x <= zx1 * 2 + 1; ++x)
      if (mySerum.frame64[(size_t)y * W * 2 + x] == kStale) ++stale;
  CHECK_EQ(stale, 0);
  // Outside the region the pass must still leave the plane alone.
  CHECK_EQ(mySerum.frame64[(size_t)0 * W * 2 + 0], kStale);
  TearDownFrame();
}

// Over HD content the layer fills the inner corners of a diagonal on the
// background (upscaleFillMarked). A sprite drawn afterwards changes the
// picture, and where its own pass no longer fills a corner the HD background
// has to come back: the frame's fill left there would be a speck of the text
// the sprite replaced.
static void Test_SpriteRegionRestoresBackgroundFill(void) {
  SetUpFrame();
  const uint32_t W = g_serumData.fwidth;
  const uint16_t kText = 0x7777, kSprite = 0x5555;
  const auto hdBackground = [](size_t i) { return (uint16_t)(0x4000 + i); };
  // The background everywhere, a colour of its own per pixel, and the HD
  // background standing in the plane.
  memset(scaledLayerCoverage, 0, (size_t)W * kH);
  for (uint32_t y = 0; y < kH; ++y)
    for (uint32_t x = 0; x < W; ++x) {
      Px(x, y, 0, (uint16_t)(0x2000 + y * W + x));
      upscaleBackgroundMask[y * W + x] = 1;
    }
  for (size_t i = 0; i < (size_t)W * kH * 4; ++i)
    mySerum.frame64[i] = hdBackground(i);
  // A diagonal one pixel wide, rising to the right from (dx, dy).
  const uint32_t dx = 4, dy = 8;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t x = dx + i, y = dy - i;
    Px(x, y, 3, kText);
    scaledLayerCoverage[y * W + x] = 1;
    upscaleBackgroundMask[y * W + x] = 0;
  }
  memcpy(upscaleRomReference, g_rom.data(), (size_t)W * kH);
  upscaleRomOverride = upscaleRomReference;
  memset(upscaleFillMarked, 0, (size_t)W * kH * 4);
  mySerum.flags = FLAG_RETURNED_64P_FRAME_OK;
  extraPlaneIsDerived = false;

  // The background pixel right of the second step: its top left quadrant
  // fills the step.
  const uint32_t px = dx + 2, py = dy - 1;
  const size_t corner = (size_t)(py * 2) * (W * 2) + px * 2;
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  CHECK_EQ(mySerum.frame64[corner], kText);

  // A sprite replaces the step above it, so the corner is no longer filled.
  const uint32_t sx = dx + 2, sy = dy - 2;
  Px(sx, sy, 2, kSprite);
  const uint16_t bounds[4] = {(uint16_t)sx, (uint16_t)sy, (uint16_t)sx,
                              (uint16_t)sy};
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true, bounds);
  CHECK_EQ(mySerum.frame64[corner], hdBackground(corner));

  upscaleRomOverride = NULL;
  memset(upscaleBackgroundMask, 0, sizeof(upscaleBackgroundMask));
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// Dynamic shadows on the extra plane
// ---------------------------------------------------------------------------

// Give one frame a shadow direction and colour on one layer, and lay a solid
// block of that layer's lit content into the extra-plane map.
static const uint32_t kShadowFrame = 1;
static const uint16_t kShadowColour = 0x1234;

static void ArmShadow(int layer, uint8_t directions) {
  std::vector<uint8_t> dir(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  std::vector<uint16_t> col(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  dir[layer] = directions;
  col[layer] = kShadowColour;
  g_serumData.dynashadowsdir.set(kShadowFrame, dir.data(), dir.size());
  g_serumData.dynashadowscol.set(kShadowFrame, col.data(), col.size());
}

static void PlaceLitBlock(int layer, uint32_t x0, uint32_t y0, uint32_t side) {
  const uint32_t w = g_serumData.fwidth * 2;
  memset(hdDynaLayerMap, 0, (size_t)w * g_serumData.fheight * 2);
  for (uint32_t y = y0; y < y0 + side; ++y)
    for (uint32_t x = x0; x < x0 + side; ++x)
      hdDynaLayerMap[(size_t)y * w + x] = (uint8_t)(layer + 1);
}

static unsigned CountShadowPixels(void) {
  unsigned n = 0;
  const size_t px = (size_t)g_serumData.fwidth * g_serumData.fheight * 4;
  for (size_t i = 0; i < px; ++i)
    if (mySerum.frame64[i] == kShadowColour) ++n;
  return n;
}

// fb5c3a1. The tables are read with MAX_DYNA_SETS_PER_FRAME_V2 entries.
// Bounding the layer index with MAX_DYNA_4COLS_PER_FRAME -- the old v1 limit,
// half the size -- silently dropped every colour set from the seventeenth on,
// so those captions were shadowed at original resolution and bare on the extra
// plane.
static void Test_EveryDynaLayerCastsItsShadow(void) {
  for (int layer = 0; layer < MAX_DYNA_SETS_PER_FRAME_V2; ++layer) {
    SetUpFrame();
    ArmShadow(layer, 1u << 5);  // straight down
    PlaceLitBlock(layer, 8, 8, 4);
    GenerateExtraPlaneShadows(kShadowFrame);
    if (CountShadowPixels() != 4)
      Fail(__FILE__, __LINE__, "layer %d cast %u shadow pixels, want 4", layer,
           CountShadowPixels());
    ++g_checks;
    TearDownFrame();
  }
}

// e9f8c07. The pass marks a pixel it has painted so a later shadow cannot
// overwrite it. That marker is not a layer, and decoding it as one indexed far
// past the end of a table of directions and colours -- so shadows cast further
// shadows, in colours no author chose, and not even the same ones twice.
static void Test_ShadowClaimMarkerIsNotALayer(void) {
  SetUpFrame();
  ArmShadow(0, 1u << 5);
  PlaceLitBlock(0, 8, 8, 4);
  GenerateExtraPlaneShadows(kShadowFrame);
  const unsigned first = CountShadowPixels();
  CHECK_EQ(first, 4);

  // Exactly the row below the block, and nothing beyond it: a shadow that was
  // decoded as a layer would cast one of its own, one row further down.
  const uint32_t w = g_serumData.fwidth * 2;
  for (uint32_t x = 8; x < 12; ++x) {
    CHECK_EQ(Hd(x, 12), kShadowColour);
    CHECK(Hd(x, 13) != kShadowColour);
    CHECK_EQ(hdDynaLayerMap[(size_t)13 * w + x], 0);
  }
  TearDownFrame();
}

// The offset is a deliberate per-colorization choice, and it has to reach the
// pass: native is one extra-plane pixel, proportional is two.
static void Test_ShadowOffsetModes(void) {
  SetUpFrame();
  ArmShadow(0, 1u << 5);
  PlaceLitBlock(0, 8, 8, 4);
  shadowOffsetModeRuntime = SERUM_SHADOW_OFFSET_NATIVE;
  GenerateExtraPlaneShadows(kShadowFrame);
  CHECK_EQ(CountShadowPixels(), 4);

  SetUpFrame();
  ArmShadow(0, 1u << 5);
  PlaceLitBlock(0, 8, 8, 4);
  shadowOffsetModeRuntime = SERUM_SHADOW_OFFSET_PROPORTIONAL;
  GenerateExtraPlaneShadows(kShadowFrame);
  CHECK_EQ(CountShadowPixels(), 8);
  TearDownFrame();
}

// A shadow belongs behind the glyph, never over it, and the first shadow to
// claim a pixel keeps it -- both as the original-resolution pass behaves.
static void Test_ShadowNeverCoversLitContent(void) {
  SetUpFrame();
  ArmShadow(0, 0xff);  // all eight directions
  PlaceLitBlock(0, 8, 8, 4);
  for (uint32_t y = 8; y < 12; ++y)
    for (uint32_t x = 8; x < 12; ++x)
      mySerum.frame64[(size_t)y * (kW * 2) + x] = 0xBEEF;
  GenerateExtraPlaneShadows(kShadowFrame);
  for (uint32_t y = 8; y < 12; ++y)
    for (uint32_t x = 8; x < 12; ++x) CHECK_EQ(Hd(x, y), 0xBEEF);
  // A ring one pixel wide around a 4x4 block.
  CHECK_EQ(CountShadowPixels(), 6 * 6 - 4 * 4);
  TearDownFrame();
}

// 8dd46b4. In layer mode the original-resolution shadow is recorded, not
// painted: the picture the upscale reads has to be shadow-free, or the pixel
// under the shadow is never rendered and nothing ever writes it.
static void Test_DeferredShadowLeavesThePlaneAlone(void) {
  SetUpFrame();
  std::vector<uint8_t> dir(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  std::vector<uint16_t> col(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  dir[0] = 1u << 5;
  col[0] = kShadowColour;
  std::vector<uint8_t> isdynapix((size_t)kW * kH, 0);
  mySerum.frame32[(size_t)6 * kW + 5] = 0xABCD;  // what the shadow will cover

  CheckDynaShadow(mySerum.frame32, mySerum.rotationsinframe32, dir.data(),
                  col.data(), 0, isdynapix.data(), 5, 5, kW, kH,
                  /*defer=*/true);

  const size_t below = (size_t)6 * kW + 5;
  CHECK_EQ(mySerum.frame32[below], 0xABCD);  // untouched, so it can be scaled
  CHECK_EQ(isdynapix[below], 0);             // and still rendered as background
  CHECK_EQ(sdShadowClaim[below], 1);
  CHECK_EQ(sdShadowColour[below], kShadowColour);

  // Replayed afterwards, for the 32p output only.
  sdDynaLayerMap[below] = 0;
  ReplayOriginalPlaneShadows();
  CHECK_EQ(mySerum.frame32[below], kShadowColour);
  CHECK_EQ(mySerum.rotationsinframe32[below * 2], 0xffff);
  TearDownFrame();
}

// The replay must not paint over content that turned out to be lit.
static void Test_ReplayedShadowYieldsToLitContent(void) {
  SetUpFrame();
  const size_t at = (size_t)6 * kW + 5;
  sdShadowClaim[at] = 1;
  sdShadowColour[at] = kShadowColour;
  sdShadowClaimAny = true;
  sdDynaLayerMap[at] = 3;  // lit dynamic content, layer 2
  mySerum.frame32[at] = 0xABCD;
  ReplayOriginalPlaneShadows();
  CHECK_EQ(mySerum.frame32[at], 0xABCD);
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// The per-pixel rotation plane
// ---------------------------------------------------------------------------

// effef51. A pixel that is in no rotation gets 0xffff in the slot AND in the
// offset. The composite copies the offset through with the colour whether the
// slot names a rotation or not, so leaving it behind reads uninitialised memory
// and makes the library's own output differ between runs.
static void Test_NoRotationWritesBothHalves(void) {
  SetUpFrame(kW, 32);
  uint16_t slot = 0x5a5a, offset = 0x5a5a;
  const bool found = ColorInRotation(0, 0x1234, &slot, &offset, false);
  CHECK(!found);
  CHECK_EQ(slot, 0xffff);
  CHECK_EQ(offset, 0xffff);
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// Frame identity hashing
// ---------------------------------------------------------------------------

// Fibonacci hashing puts the entropy in the HIGH bits. Taking the low ones sent
// nearly every frame to the same slot -- correct, but 22 us a frame instead of
// 4.8 on a real colorization.
static void Test_FrameDwordSlotUsesHighBits(void) {
#ifdef SERUM_ACCEL_REFERENCE_IN_TEST_TU
  using namespace serum_accel;
  SetUpFrame();
  FrameDwordSet& set = frameDwordSets[0];
  CHECK(AllocateFrameDwordSet(set, kW, kH));
  // Values that differ only high up. Fibonacci hashing carries its entropy
  // upwards, so taking the low bits of the product sends every one of these to
  // the same slot -- still correct, and 22 us a frame instead of 4.8.
  std::vector<int> used(set.mask + 1, 0);
  for (uint32_t i = 1; i <= 64; ++i) used[FrameDwordSlot(set, i << 24)] = 1;
  int distinct = 0;
  for (size_t i = 0; i < used.size(); ++i) distinct += used[i];
  CHECK(distinct > 32);
  TearDownFrame();
#endif
}

// ---------------------------------------------------------------------------
// Thousands separators
// ---------------------------------------------------------------------------

// A comma is one narrow column of its own, and Scale2x will happily bridge it
// to the digit beside it. It is taken out of the picture before scaling and
// stamped back line-doubled, so it keeps exactly the shape the ROM drew.
static void Test_SeparatorIsNotFusedWithTheDigit(void) {
  SetUpFrame(48, 24);
  const uint16_t kDigit = 0xffe0;
  // Three groups of three digit columns, separated by a one-pixel comma that
  // sits below the text baseline.
  const uint32_t top = 6, bottom = 15;
  uint32_t x = 2;
  for (int group = 0; group < 3; ++group) {
    for (int d = 0; d < 3; ++d, x += 3) {
      for (uint32_t y = top; y <= bottom; ++y) {
        Px(x, y, 15, kDigit);
        Px(x + 1, y, 15, kDigit);
      }
    }
    if (group < 2) {
      Px(x, bottom, 15, kDigit);      // the comma: one column, two pixels,
      Px(x, bottom + 1, 15, kDigit);  // hanging below the baseline
      x += 2;
    }
  }
  for (size_t i = 0; i < (size_t)48 * 24; ++i)
    sdDynaLayerMap[i] = mySerum.frame32[i] ? 1 : 0;
  separatorMaskValid = false;

  const uint32_t found = DetectSeparators(48, 24);
  CHECK_EQ(found, 2);
  CHECK_EQ(separatorMask[(size_t)bottom * 48 + 11], 1);
  CHECK_EQ(separatorMask[(size_t)bottom * 48 + 22], 1);
  // A digit column is never a separator.
  CHECK_EQ(separatorMask[(size_t)bottom * 48 + 2], 0);
  CHECK_EQ(separatorMask[(size_t)top * 48 + 2], 0);
  TearDownFrame();
}

// Build a score line and report whether the filter recognizes its separators:
// `tall` rows of digits in `shades` gradient bands, commas `cw` by `ch`
// hanging below the baseline in the colour that band gives them.
static uint32_t SeparatorsFoundFor(uint32_t tall, int shades, uint32_t cw,
                                   uint32_t ch) {
  const uint32_t W = g_serumData.fwidth, H = g_serumData.fheight;
  memset(mySerum.frame32, 0, (size_t)W * H * sizeof(uint16_t));
  memset(sdDynaLayerMap, 0, (size_t)W * H);
  std::fill(g_rom.begin(), g_rom.end(), 0);
  const uint32_t top = 4, bottom = top + tall - 1;
  uint32_t x = 4;
  int digits = 0;
  while (x + 6 < W - 4) {
    for (uint32_t dy = 0; dy < tall; ++dy) {
      const int band = shades > 1 ? (int)(dy * shades / tall) : 0;
      const uint16_t colour = (uint16_t)(0xffe0 - band * 0x0420);
      for (uint32_t dx = 0; dx < 5; ++dx) {
        if (dx > 0 && dx < 4 && dy > 0 && dy < tall - 1) continue;
        mySerum.frame32[(top + dy) * W + x + dx] = colour;
        g_rom[(top + dy) * W + x + dx] = 15;  // one shade, gradient in colour
        sdDynaLayerMap[(top + dy) * W + x + dx] = 1;
      }
    }
    x += 6;
    if (++digits % 3 == 0 && x + cw + 6 < W - 4) {
      const uint16_t colour =
          (uint16_t)(0xffe0 - (shades > 1 ? shades - 1 : 0) * 0x0420);
      for (uint32_t cy = 0; cy < ch; ++cy)
        for (uint32_t dx = 0; dx < cw; ++dx) {
          const uint32_t yy = bottom - (ch - 1) + cy + 1;
          if (yy >= H) continue;
          mySerum.frame32[yy * W + x + dx] = colour;
          g_rom[yy * W + x + dx] = 15;
          sdDynaLayerMap[yy * W + x + dx] = 1;
        }
      x += cw + 1;
    }
  }
  separatorMaskValid = false;
  return DetectSeparators(W, H);
}

// What the filter will and will not accept as a thousands separator.
//
// Detection runs on the ROM's shades, so a score font drawn as a colour
// gradient is still one glyph here and the allowance follows its height: three
// rows of descender on a six-row font, four on an eight-row one, five on a
// twelve-row one. Judged on the colorized plane instead, each colour of that
// gradient is a horizontal band a few rows tall, the allowance is computed from
// the band, and every font gets the same three rows however large it is.
//
// The WIDTH is still a fixed two columns and does not follow the font. No
// colorization to hand draws a wider separator, so widening it would be a
// change made blind; this states the bound so that changing it is deliberate.
// Several Stern games wipe a score away one row at a time from the top rather
// than blinking it. Two rows in, the fragment that is left is too short for the
// analysis to place a bottom line, and the commas stop being recognized -- so
// they fuse with the remains of the digits in the upscale, exactly when those
// remains are hardest to read. The commas themselves never moved, so the
// decision made while the number was whole is carried until the wipe reaches
// them.
//
// Drawn from the frame the effect was reported on: "1,113,134" on bdk_294,
// whose own digits are what make the fragment ambiguous. A score of solid
// blocks keeps enough of a bottom line to be recognized all the way down, so it
// cannot show the rule working.
static void Test_SeparatorSurvivesARowWipe(void) {
  SetUpFrame(128, 32);
  const uint32_t W = g_serumData.fwidth, H = g_serumData.fheight;
  static const char* kScore[] = {
      "###...###..#..###...###.###.###.", "..#.....#.##..#.......#.#.#.#.#.",
      ".#.....#...#..###....#..###.#.#.", ".#.....#...#....#....#....#.#.#.",
      ".#..#..#..###.###.#..#..###.###.", "...#.............#..............",
  };
  const uint32_t kTop = 1, kLeft = 8;
  const uint32_t kRows = (uint32_t)(sizeof(kScore) / sizeof(kScore[0]));
  const auto draw = [&]() {
    memset(mySerum.frame32, 0, (size_t)W * H * sizeof(uint16_t));
    memset(sdDynaLayerMap, 0, (size_t)W * H);
    std::fill(g_rom.begin(), g_rom.end(), 0);
    for (uint32_t r = 0; r < kRows; ++r)
      for (uint32_t c = 0; kScore[r][c]; ++c) {
        if (kScore[r][c] != '#') continue;
        const size_t i = (size_t)(kTop + r) * W + kLeft + c;
        mySerum.frame32[i] = 0xffe0;
        g_rom[i] = 15;
        sdDynaLayerMap[i] = 1;
      }
  };
  const auto detect = [&]() {
    separatorMaskValid = false;
    return DetectSeparators(W, H);
  };
  const auto wipeTo = [&](uint32_t lastRow) {
    for (uint32_t y = kTop; y <= lastRow; ++y)
      for (uint32_t x = 0; x < W; ++x) {
        mySerum.frame32[(size_t)y * W + x] = 0;
        g_rom[(size_t)y * W + x] = 0;
        sdDynaLayerMap[(size_t)y * W + x] = 0;
      }
  };

  draw();
  const uint32_t whole = detect();
  CHECK_EQ(whole, 2);  // both commas of "1,113,134"

  // Eaten from the top, one row per frame. Both commas keep their decision.
  for (uint32_t y = kTop; y <= kTop + 2; ++y) {
    wipeTo(y);
    const uint32_t got = detect();
    ++g_checks;
    if (got != whole)
      Fail(__FILE__, __LINE__, "rows %u..%u wiped: %u separators, expected %u",
           kTop, y, got, whole);
  }

  // And the memory is what is doing that: the same fragment, judged on its own,
  // has already lost them.
  rememberedSeparatorCount = 0;
  CHECK(detect() < whole);

  // The memory ends where the comma does. Its window reaches one row above it,
  // so wiping that row drops it rather than holding a decision about a picture
  // that has changed.
  draw();
  CHECK_EQ(detect(), whole);
  wipeTo(kTop + 3);  // row 4, the margin over the comma on row 5
  CHECK(detect() < whole);
  TearDownFrame();
}

// Draw ROM shades given as text, one hex digit per pixel and '.' for black, as
// dynamic content.
static void DrawShades(const char* const* rows, uint32_t count) {
  const uint32_t W = g_serumData.fwidth, H = g_serumData.fheight;
  memset(mySerum.frame32, 0, (size_t)W * H * sizeof(uint16_t));
  memset(sdDynaLayerMap, 0, (size_t)W * H);
  std::fill(g_rom.begin(), g_rom.end(), 0);
  for (uint32_t y = 0; y < count; ++y)
    for (uint32_t x = 0; rows[y][x]; ++x) {
      const char c = rows[y][x];
      if (c == '.') continue;
      const size_t i = (size_t)y * W + x;
      g_rom[i] = (uint8_t)(c <= '9' ? c - '0' : c - 'a' + 10);
      mySerum.frame32[i] = (uint16_t)(0x1000 + g_rom[i]);
      sdDynaLayerMap[i] = 1;
    }
  separatorMaskValid = false;
}

// The commas of a score are judged in the score's own line of text.
//
// Two pairs of consecutive pictures recorded from spagb_100. In each, a score
// stands still and something else in the same columns changes: a countdown
// right below the commas, and a ring that crosses the score in its shade.
// Judged by columns over the full height of the display, the commas were not
// found in the first picture and found in the second, so they jumped from
// scaled to line doubled while the score did not change.
static void Test_SeparatorsAreJudgedInTheirOwnLine(void) {
  static const char* kCountdownBefore[] = {
      "..f..fff.fff...fff.fff.fff...fff.fff.fff",
      ".ff..f...f.....f.f.f...f.f...f.f...f.f.f",
      "..f..fff.fff...fff.fff.fff...fff..ff.f.f",
      "..f....f.f.f.....f.f.f...f.....f...f.f.f",
      ".fff.fff.fff.f.fff.fff.fff.f.fff.fff.fff",
      "............f.............f.............",
      "......................................f.",
      ".....................................ff.",
      "......................................f.",
      "......................................f.",
      ".....................................fff",
      "........................................",
  };
  static const char* kCountdownAfter[] = {
      "..f..fff.fff...fff.fff.fff...fff.fff.fff",
      ".ff..f...f.....f.f.f...f.f...f.f...f.f.f",
      "..f..fff.fff...fff.fff.fff...fff..ff.f.f",
      "..f....f.f.f.....f.f.f...f.....f...f.f.f",
      ".fff.fff.fff.f.fff.fff.fff.f.fff.fff.fff",
      "............f.............f.............",
      "........................................",
      "........................................",
      "........................................",
      "........................................",
      "........................................",
      "........................................",
  };
  static const char* kRingBefore[] = {
      "............................................fff.fff.",
      "...........................fffffffff..........f...f.",
      "........................fff5555f5555fff......ff..ff.",
      "......................ff5555555f44f4555ff.....f...f.",
      "....................ff555555555f44f444455ff.fff.fff.",
      "...................f55f55555555f44f44444f55f........",
      "..................f577f55555555f4ff44444f335f.......",
      ".................f57777f5555555f4ff4444f33335f......",
      "................f5777777f555555f4ff444f3333335f.....",
      "...............f57777777f555555f4f4444f33333335f....",
      "..............f5...77777f555555f4f4444f333333335f...",
      "..............f.fff.77777f55555f4f444f3333333335f...",
      "...............fffff..7777f5555fff44f3333333333f5f..",
      ".............ff.....ff.777f5555fff44f33333333ff25f..",
      "............f..cccf7..f.77f5555fff44f3333333f22225f.",
      "...........f.5cccccff7.f.77f5fffff4f333333ff222225f.",
      "..........f.f5cccccccf7.f.7ff.....ff33333f22222225f.",
      ".........f.f5cccccccccf7.f..........f333f2222222225f",
      "ff.f....ff.f5ccccccccccf.ff..........fff22222222225f",
      ".f.ff.ff.f.f5ccccccccccc.f.f..f.f.fff.f222222222225f",
      "ff.f.f..f..f5cccccccccccf.f.f.f.f.f...f222222222225f",
      "...f....f..f5ccccccccccf..f...ff..ff...f22222222225f",
      "ff.f....f..f5ccccccccccf..f...f.f.f....f22222222225f",
      "........f..fffffffffffff..f...f.f.fff..fffffffffffff",
      "3333333.f.333333333333333.f.333333333333333333333333",
      ".fff....f..fff.fff...fff..f..fff....................",
      ".f......f....f.f.f...f.f..f..f.f....................",
      ".fff.....f.fff.fff...f.f.f.f.f.f....................",
      "...f.....f.f...f.f...f.f.f.f.f.f....................",
      ".fff.f.f.f.fff.fff.f.fff.f.f.fff....................",
      "....f.....f.......f.....f...........................",
      "...........f...........f............................",
  };
  static const char* kRingAfter[] = {
      "............................................fff.fff.",
      "...........................fffffffff..........f...f.",
      "........................fff5555f5555fff......ff..ff.",
      "......................ff5555555f44f4555ff.....f...f.",
      "....................ff555555555f44f444455ff.fff.fff.",
      "...................f55f55555555f44f44444f55f........",
      "..................f577f55555555f4ff44444f335f.......",
      ".................f57777f5555555f4ff4444f33335f......",
      "................f5777777f555555f4ff444f3333335f.....",
      ".....................777f555555f4f4444f33333335f....",
      "..............5555555..7f555555f4f4444f333333335f...",
      "............55.......55.7f55555f4f444f3333333335f...",
      "...........5..5f77777..5.7f5555fff44f3333333333f5f..",
      "..........5..f5cff77777.5.f5555fff44f33333333ff25f..",
      ".........5..f5ccccf77777.5.5555fff44f3333333f22225f.",
      "........5...f5cccccff7777.5.5fffff4f333333ff222225f.",
      "........5...f5cccccccf777.5.f.....ff33333f22222225f.",
      ".......5...f5cccccccccf777.5........f333f2222222225f",
      "ff.f...5...f5ccccccccccfff.5.........fff22222222225f",
      ".f.ff..5...f5cccccccccccf..5..f.f.fff.f222222222225f",
      "ff.f..5....f5cccccccccccf.f.5.f.f.f...f222222222225f",
      "...f..5....f5ccccccccccf..f.5.ff..ff...f22222222225f",
      "ff.f..5....f5ccccccccccf..f.5.f.f.f....f22222222225f",
      "......5....fffffffffffff..f.5.f.f.fff..fffffffffffff",
      "33333.5.3333333333333333333.5.3333333333333333333333",
      ".fff..5.f..fff.fff...fff.ff.5.ff....................",
      ".f....5.f....f.f.f...f.f.f..5..f....................",
      ".fff...5...fff.fff...f.f.f.5.f.f....................",
      "...f...5...f...f.f...f.f.f.5.f.f....................",
      ".fff.f.5.f.fff.fff.f.fff.f.5.fff....................",
      "....f...5.........f.......5.........................",
      "........5.................5.........................",
  };
  struct Case {
    const char* name;
    const char* const* before;
    const char* const* after;
    uint32_t rows;
    uint32_t x[2], y;  // the tails of the commas that have to stay marked
  };
  const Case cases[] = {
      {"countdown", kCountdownBefore, kCountdownAfter, 12, {12, 26}, 5},
      {"ring", kRingBefore, kRingAfter, 32, {4, 18}, 30},
  };
  for (const Case& c : cases) {
    SetUpFrame(128, 32);  // without separators remembered from the last case
    for (int picture = 0; picture < 2; ++picture) {
      DrawShades(picture ? c.after : c.before, c.rows);
      DetectSeparators(128, 32);
      for (const uint32_t x : c.x) {
        ++g_checks;
        if (!separatorMask[(size_t)c.y * 128 + x])
          Fail(__FILE__, __LINE__, "%s, picture %d: no separator at %u,%u",
               c.name, picture, x, c.y);
      }
    }
    TearDownFrame();
  }
}

// What crosses a score covers a separator for a few frames, and is still over
// the digits beside it when it has left the separator. Too little of the line
// is left then to find the separator again, but the picture around it is the
// one it was found in, and so is the decision.
static void Test_SeparatorSurvivesAnInterruption(void) {
  static const char* kScore[] = {
      "fff.fff...fff.fff.fff", "f.f...f...f.f.f.f.f.f", "f.f.fff...f.f.f.f.f.f",
      "f.f.f.....f.f.f.f.f.f", "fff.fff.f.fff.fff.fff", ".......f.............",
  };
  // A bar over the separator...
  static const char* kCovered[] = {
      "fff.f.777.ff.fff.fff.", "f.f...777.f.f.f.f.f.f", "f.f.ff777.f.f.f.f.f.f",
      "f.f.f.777.f.f.f.f.f.f", "fff.ff777.fff.fff.fff", "......777............",
  };
  // ...and over the digits to either side, the separator clear of it.
  static const char* kBeside[] = {
      "777.fff...777.777.777", "777...f...777.777.777", "777.fff...777.777.777",
      "777.f.....777.777.777", "777.fff.f.f77.777.777", "777....f....7.777.777",
  };
  const size_t tail = (size_t)5 * 128 + 7;
  SetUpFrame(128, 32);
  DrawShades(kScore, 6);
  DetectSeparators(128, 32);
  CHECK_EQ(separatorMask[tail], 1);
  DrawShades(kCovered, 6);
  DetectSeparators(128, 32);
  CHECK_EQ(separatorMask[tail], 0);
  DrawShades(kBeside, 6);
  DetectSeparators(128, 32);
  CHECK_EQ(separatorMask[tail], 1);

  // And the memory is what does that.
  rememberedSeparatorCount = 0;
  DetectSeparators(128, 32);
  CHECK_EQ(separatorMask[tail], 0);
  TearDownFrame();
}

static void Test_SeparatorEnvelopeFollowsTheFont(void) {
  SetUpFrame(128, 32);
  struct Case {
    uint32_t tall, cw, ch;
    bool want;
  };
  const Case cases[] = {
      // Always recognized, at every size.
      {6, 1, 2, true},
      {16, 1, 2, true},
      {6, 2, 3, true},
      {16, 2, 3, true},
      // A descender of four rows needs a font tall enough to justify it.
      {6, 2, 4, false},
      {8, 2, 4, true},
      {16, 2, 4, true},
      // Five needs taller still.
      {8, 2, 5, false},
      {12, 2, 5, true},
      // Three columns is beyond the fixed width bound at every size.
      {6, 3, 3, false},
      {16, 3, 3, false},
  };
  for (const Case& c : cases) {
    const bool got = SeparatorsFoundFor(c.tall, 3, c.cw, c.ch) != 0;
    ++g_checks;
    if (got != c.want)
      Fail(__FILE__, __LINE__, "%u-row font, %ux%u separator: %s, expected %s",
           c.tall, c.cw, c.ch, got ? "recognized" : "not recognized",
           c.want ? "recognized" : "not recognized");
  }
  TearDownFrame();
}

// The same separator drawn twice on one line is treated the same way, whatever
// digits happen to sit beside it.
//
// spagb_100 frame 38 shows "36,269,900" in a gradient font, and its two commas
// are the same three pixels. Judged on the colorized plane they fell into
// different column groups of one colour -- nine glyph bottoms under the first,
// four under the second -- and only the first was recognized. Which of them
// survived came down to the value on the display.
static void Test_IdenticalSeparatorsAreTreatedAlike(void) {
  SetUpFrame(128, 32);
  // Sixteen digits fit across the frame, so five separators -- and every one
  // of them has to be found, not whichever ones the digits beside them happen
  // to favour.
  CHECK_EQ(SeparatorsFoundFor(8, 3, 1, 2), 5);
  // The same line without the gradient, which always worked, to show the two
  // now agree.
  CHECK_EQ(SeparatorsFoundFor(8, 1, 1, 2), 5);
  TearDownFrame();
}

// Two lines of scores in one dynamic zone, with a border down the side.
//
// The column heights are measured as the longest UNBROKEN run of rows, not as
// how many rows the colour covers in that column. A second line puts a second
// run in the same columns, so a total would be two glyphs tall and the
// allowance built on it would grow with every line added -- at three lines it
// would exceed the display and nothing could ever be cut out. The longest run
// is one glyph however many lines there are.
static void Test_TwoLinesOfScoresKeepTheirSeparators(void) {
  SetUpFrame(64, 32);
  const uint16_t kText = 0xffe0;
  const auto lit = [&](uint32_t x, uint32_t y) {
    Px(x, y, 15, kText);
    sdDynaLayerMap[(size_t)y * 64 + x] = 1;
  };
  // Two lines of four digits with a comma, one above the other, a blank row
  // between them, in the same zone.
  for (int line = 0; line < 2; ++line) {
    const uint32_t top = 4 + (uint32_t)line * 12, bottom = top + 7;
    uint32_t x = 4;
    for (int d = 0; d < 4; ++d, x += 3)
      for (uint32_t y = top; y <= bottom; ++y) {
        lit(x, y);
        lit(x + 1, y);
      }
    lit(x + 1, bottom - 1);
    lit(x + 1, bottom);
    lit(x, bottom + 1);
    x += 3;
    for (int d = 0; d < 4; ++d, x += 3)
      for (uint32_t y = top; y <= bottom; ++y) {
        lit(x, y);
        lit(x + 1, y);
      }
  }
  separatorMaskValid = false;
  const uint32_t both = DetectSeparators(64, 32);
  CHECK_EQ(both, 2);  // one separator on each line

  // A border down the side in the same shade and the same zone, placed just
  // inside the spacing that still reads as one run -- otherwise it would not
  // join the text and the test would prove nothing.
  uint32_t lastLit = 0;
  for (uint32_t x = 0; x < 64; ++x)
    for (uint32_t y = 0; y < 32; ++y)
      if (sdDynaLayerMap[(size_t)y * 64 + x]) lastLit = x;
  const uint32_t borderX = lastLit + 2;
  CHECK(borderX < 64);
  for (uint32_t y = 0; y < 32; ++y) lit(borderX, y);
  separatorMaskValid = false;
  CHECK_EQ(DetectSeparators(64, 32), both);
  TearDownFrame();
}

// The left-hand zone of a Stern SAM ROM: up to four player scores stacked in
// one dynamic zone, the active player's drawn larger than the rest, the value
// of the current shot under it, and the divider down the side of the zone.
//
// Everything here shares one column group, so every one of these has to keep
// its separator: several lines, more than one type size among them, and a
// full-height rule alongside.
static void Test_SternStyleScoreColumnKeepsEverySeparator(void) {
  SetUpFrame(64, 32);
  const uint16_t kText = 0xffe0;
  const auto lit = [&](uint32_t x, uint32_t y) {
    Px(x, y, 15, kText);
    sdDynaLayerMap[(size_t)y * 64 + x] = 1;
  };
  // One line of "N,NNN": four digits with a separator after the first.
  const auto line = [&](uint32_t top, uint32_t height, uint32_t stroke) {
    const uint32_t bottom = top + height - 1;
    uint32_t x = 3;
    for (uint32_t dx = 0; dx < stroke; ++dx)
      for (uint32_t y = top; y <= bottom; ++y) lit(x + dx, y);
    x += stroke + 1;
    lit(x, bottom - 1);
    lit(x, bottom);
    lit(x - 1, bottom + 1);  // the separator's tail
    x += 2;
    for (int d = 0; d < 3; ++d, x += stroke + 1)
      for (uint32_t dx = 0; dx < stroke; ++dx)
        for (uint32_t y = top; y <= bottom; ++y) lit(x + dx, y);
  };
  // Spaced as a display spaces them: a separator hangs one row below its line,
  // and the next line starts below that.
  line(1, 5, 2);   // player 1
  line(8, 5, 2);   // player 2
  line(15, 7, 3);  // the active player, drawn larger
  line(25, 5, 2);  // the value of the current shot

  separatorMaskValid = false;
  const uint32_t found = DetectSeparators(64, 32);
  CHECK_EQ(found, 4);  // one per line, the larger one included

  // ...and the divider down the side changes none of it.
  uint32_t lastLit = 0;
  for (uint32_t x = 0; x < 64; ++x)
    for (uint32_t y = 0; y < 32; ++y)
      if (sdDynaLayerMap[(size_t)y * 64 + x]) lastLit = x;
  const uint32_t dividerX = lastLit + 2;
  CHECK(dividerX < 64);
  for (uint32_t y = 0; y < 32; ++y) lit(dividerX, y);
  separatorMaskValid = false;
  CHECK_EQ(DetectSeparators(64, 32), found);
  TearDownFrame();
}

// A separator is scaled as a shape of its own, not stamped flat.
//
// A comma is a body with its tail one row down and one column across, and the
// diagonal between those is exactly what the scaler is for. Line doubling it --
// which is how it was kept from bridging to the digit beside it -- left the two
// halves meeting at a corner while every glyph around them was smoothed.
// Scaling a picture holding nothing but the separators keeps both properties.
// Lays out a score line: four digits, a comma, four more. `gap` is how many
// empty columns separate the comma from the digit before it.
static uint32_t g_commaBodyX = 0, g_commaTailX = 0, g_commaBottom = 0;
static void BuildScoreWithComma(uint32_t gap) {
  const uint16_t kText = 0xffe0;
  const uint32_t top = 8, bottom = 17;
  const auto lit = [&](uint32_t x, uint32_t y) {
    Px(x, y, 15, kText);
    sdDynaLayerMap[(size_t)y * g_serumData.fwidth + x] = 1;
  };
  uint32_t x = 2;
  for (int d = 0; d < 4; ++d, x += 3)
    for (uint32_t y = top; y <= bottom; ++y) {
      lit(x, y);
      lit(x + 1, y);
    }
  // The comma: a body of two pixels on the bottom line, its tail one row below
  // and one column across.
  const uint32_t tailX = x - 1 + gap, bodyX = tailX + 1;
  lit(bodyX, bottom - 1);
  lit(bodyX, bottom);
  lit(tailX, bottom + 1);
  x = bodyX + 2;
  for (int d = 0; d < 4; ++d, x += 3)
    for (uint32_t y = top; y <= bottom; ++y) {
      lit(x, y);
      lit(x + 1, y);
    }
  g_commaBodyX = bodyX;
  g_commaTailX = tailX;
  g_commaBottom = bottom;
  separatorMaskValid = false;
}

static void Test_SeparatorIsScaledAsItsOwnShape(void) {
  SetUpFrame(64, 32);
  BuildScoreWithComma(1);
  const uint32_t W = 64, bottom = g_commaBottom;
  CHECK(DetectSeparators(64, 32) > 0);
  // The whole comma, both halves, or there is nothing to round.
  CHECK_EQ(separatorMask[(size_t)(bottom - 1) * W + g_commaBodyX], 1);
  CHECK_EQ(separatorMask[(size_t)bottom * W + g_commaBodyX], 1);
  CHECK_EQ(separatorMask[(size_t)(bottom + 1) * W + g_commaTailX], 1);

  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);

  // These columns hold the comma and nothing else, so everything counted here
  // is the separator. Line doubling its three source pixels gives twelve
  // extra-plane pixels; the corner between body and tail is filled from both
  // sides, so there are fourteen.
  unsigned painted = 0;
  for (uint32_t y = (bottom - 1) * 2; y <= (bottom + 1) * 2 + 1; ++y)
    for (uint32_t x2 = g_commaTailX * 2; x2 <= g_commaBodyX * 2 + 1; ++x2)
      if (mySerum.frame64[(size_t)y * 128 + x2] == 0xffe0) ++painted;
  CHECK_EQ(painted, 14);
  TearDownFrame();
}

// A separator touching the digit beside it is exactly what the filter exists
// for, and there the shape cannot be grown: following the connection would
// swallow the digit and line double it. Only the descending columns are taken,
// as before, so the comma keeps its square tail and the digit is untouched.
static void Test_SeparatorTouchingADigitIsNotGrown(void) {
  SetUpFrame(64, 32);
  BuildScoreWithComma(0);  // the tail now sits diagonally against the digit
  const uint32_t W = 64, bottom = g_commaBottom;
  CHECK(DetectSeparators(64, 32) > 0);
  CHECK_EQ(separatorMask[(size_t)(bottom + 1) * W + g_commaTailX], 1);
  CHECK_EQ(separatorMask[(size_t)bottom * W + g_commaBodyX], 0);
  CHECK_EQ(separatorMask[(size_t)(bottom - 1) * W + g_commaBodyX], 0);
  // And nothing of the digit before it.
  for (uint32_t y = 8; y <= bottom; ++y)
    CHECK_EQ(separatorMask[(size_t)y * W + g_commaTailX - 1], 0);
  TearDownFrame();
}

// ...and it still carries its dyna layer, so the shadow pass gives it a shadow
// like any other dynamic pixel -- following the shape that was drawn, corner
// pixels included, rather than a square one.
static void Test_SeparatorStillCastsAShadow(void) {
  SetUpFrame(64, 32);
  BuildScoreWithComma(1);
  CHECK(DetectSeparators(64, 32) > 0);
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
  // Every extra-plane pixel the tail painted names the layer it belongs to,
  // which is what GenerateExtraPlaneShadows() works from.
  unsigned withLayer = 0;
  for (uint32_t y = (g_commaBottom + 1) * 2; y <= (g_commaBottom + 1) * 2 + 1;
       ++y)
    for (uint32_t x2 = g_commaTailX * 2; x2 < g_commaTailX * 2 + 2; ++x2)
      if (hdDynaLayerMap[(size_t)y * 128 + x2] == 1) ++withLayer;
  CHECK_EQ(withLayer, 4);
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// Colorize_Framev2: the render itself
// ---------------------------------------------------------------------------

// A colorization with one frame and one background, sized to the synthetic
// frame. Everything is empty until a test fills it in.
static const uint32_t kFrameId = 1;
// The render is gated on the original plane being 32 rows, so these use a full
// height rather than the shorter frame the scaling tests are built on.
static const uint32_t kCH = 32;

static void SetUpColorization(void) {
  SetUpFrame(kW, kCH);
  const size_t px = (size_t)kW * kCH;
  g_serumData.nframes = 4;
  g_serumData.nocolors = 16;
  g_serumData.nbackgrounds = 1;
  g_serumData.frameHasDynamic.assign(g_serumData.nframes, 0);
  g_serumData.frameHasDynamicExtra.assign(g_serumData.nframes, 0);

  const std::vector<uint16_t> noColours(px, 0);
  g_serumData.cframes_v2.set(kFrameId, noColours.data(), px);
  const std::vector<uint16_t> bg(px, 0);
  g_serumData.backgroundframes_v2.set(0, bg.data(), px);
  const std::vector<uint8_t> noMask(px, 0);
  g_serumData.backgroundmask.set(kFrameId, noMask.data(), px);
  // 0xffff means "no background for this frame".
  const uint16_t noBackground[1] = {0xffff};
  g_serumData.backgroundIDs.set(kFrameId, noBackground, 1);
  // isextraframe is index-based and its no-data value is 0, which is already
  // "this frame has no extra-resolution content" -- leaving it unset says that.

  isoriginalrequested = true;
  isextrarequested = false;
  isoriginalfallbackrequested = false;
  upscaleExtraFromOriginal = false;  // plain 32p render, no layer mode
  mySerum.width32 = kW;
}

// Give the frame a dynamic zone: `mask` selects which pixels belong to colour
// set `couche`, and that set maps each ROM shade to a colour.
static void GiveFrameADynamicZone(const std::vector<uint8_t>& active,
                                  uint8_t couche,
                                  const std::vector<uint16_t>& shadeToColour) {
  const size_t px = (size_t)kW * kCH;
  g_serumData.frameHasDynamic[kFrameId] = 1;
  const std::vector<uint8_t> couches(px, couche);
  g_serumData.dynamasks.set(kFrameId, couches.data(), px);
  g_serumData.dynamasks_active.set(kFrameId, active.data(), px);
  std::vector<uint16_t> sets(
      (size_t)MAX_DYNA_SETS_PER_FRAME_V2 * g_serumData.nocolors, 0);
  for (uint32_t i = 0; i < g_serumData.nocolors && i < shadeToColour.size();
       ++i)
    sets[(size_t)couche * g_serumData.nocolors + i] = shadeToColour[i];
  g_serumData.dyna4cols_v2.set(kFrameId, sets.data(), sets.size());
}

// Static content comes through untouched: every pixel of the 32p output is the
// colour the colorization stored for it, whatever the ROM shade was.
static void Test_StaticContentIsTakenFromTheFrame(void) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  std::vector<uint16_t> colours(px);
  for (size_t i = 0; i < px; ++i) colours[i] = (uint16_t)(0x1000 + (i % 501));
  g_serumData.cframes_v2.set(kFrameId, colours.data(), px);

  std::vector<uint8_t> rom(px);
  for (size_t i = 0; i < px; ++i) rom[i] = (uint8_t)(i % 16);
  Colorize_Framev2(rom.data(), kFrameId);

  for (size_t i = 0; i < px; ++i) CHECK_EQ(mySerum.frame32[i], colours[i]);
  TearDownFrame();
}

// Where the background mask is set and the ROM lit nothing, the background
// image shows through instead of the frame's own colour.
static void Test_BackgroundShowsThroughItsMask(void) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> colours(px, 0x0111);
  g_serumData.cframes_v2.set(kFrameId, colours.data(), px);
  const std::vector<uint16_t> bg(px, 0x0222);
  g_serumData.backgroundframes_v2.set(0, bg.data(), px);
  std::vector<uint8_t> mask(px, 0);
  for (uint32_t x = 0; x < kW; ++x) mask[(size_t)4 * kW + x] = 1;  // one row
  g_serumData.backgroundmask.set(kFrameId, mask.data(), px);
  const uint16_t background[1] = {0};
  g_serumData.backgroundIDs.set(kFrameId, background, 1);

  std::vector<uint8_t> rom(px, 0);
  rom[(size_t)4 * kW + 3] = 5;  // one lit pixel on the masked row
  Colorize_Framev2(rom.data(), kFrameId);

  for (uint32_t x = 0; x < kW; ++x) {
    const size_t i = (size_t)4 * kW + x;
    // Lit pixels keep the frame's colour; the rest show the background.
    CHECK_EQ(mySerum.frame32[i], x == 3 ? 0x0111 : 0x0222);
  }
  // A row outside the mask is the frame's colour throughout.
  for (uint32_t x = 0; x < kW; ++x)
    CHECK_EQ(mySerum.frame32[(size_t)5 * kW + x], 0x0111);
  TearDownFrame();
}

// Inside a dynamic zone the colour comes from the zone's own set, indexed by
// the ROM shade -- which is what makes the same artwork recolour as the game
// changes the set, and what the whole dynamic-content path exists for.
static void Test_DynamicZoneColoursComeFromItsSet(void) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> statics(px, 0x0111);
  g_serumData.cframes_v2.set(kFrameId, statics.data(), px);

  std::vector<uint8_t> active(px, 0);
  for (uint32_t x = 0; x < 8; ++x) active[(size_t)6 * kW + x] = 1;
  std::vector<uint16_t> shadeToColour(16, 0);
  for (int i = 0; i < 16; ++i) shadeToColour[i] = (uint16_t)(0x2000 + i);
  GiveFrameADynamicZone(active, /*couche=*/3, shadeToColour);

  std::vector<uint8_t> rom(px, 0);
  for (uint32_t x = 0; x < 8; ++x) rom[(size_t)6 * kW + x] = (uint8_t)(x + 1);
  Colorize_Framev2(rom.data(), kFrameId);

  for (uint32_t x = 0; x < 8; ++x)
    CHECK_EQ(mySerum.frame32[(size_t)6 * kW + x], 0x2000 + x + 1);
  // Outside the zone the static colour stands.
  CHECK_EQ(mySerum.frame32[(size_t)6 * kW + 9], 0x0111);
  CHECK_EQ(mySerum.frame32[(size_t)7 * kW + 0], 0x0111);
  TearDownFrame();
}

// A dynamic zone is only dynamic where its active mask says so; elsewhere the
// frame's static colour stands even though the zone's colour set covers it.
static void Test_DynamicZoneOnlyAppliesWhereActive(void) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> statics(px, 0x0111);
  g_serumData.cframes_v2.set(kFrameId, statics.data(), px);

  std::vector<uint8_t> active(px, 0);
  active[(size_t)6 * kW + 2] = 1;
  std::vector<uint16_t> shadeToColour(16, 0x2222);
  GiveFrameADynamicZone(active, /*couche=*/0, shadeToColour);

  std::vector<uint8_t> rom(px, 4);  // every pixel lit, same shade
  Colorize_Framev2(rom.data(), kFrameId);

  CHECK_EQ(mySerum.frame32[(size_t)6 * kW + 2], 0x2222);
  CHECK_EQ(mySerum.frame32[(size_t)6 * kW + 1], 0x0111);
  CHECK_EQ(mySerum.frame32[(size_t)6 * kW + 3], 0x0111);
  TearDownFrame();
}

// Under a background mask an unlit pixel shows the background before the
// dynamic zone is ever asked -- unless FLAG_SCENE_REPLACE_DYNAMIC_BLACK is in
// force, where the zone's colour decides: a set that gives shade 0 a colour
// keeps it, and one that leaves shade 0 black still shows the background.
static void Test_UnlitDynamicColourBeatsTheBackgroundOnRequest(void) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> bg(px, 0x0222);
  g_serumData.backgroundframes_v2.set(0, bg.data(), px);
  const std::vector<uint8_t> mask(px, 1);
  g_serumData.backgroundmask.set(kFrameId, mask.data(), px);
  const uint16_t background[1] = {0};
  g_serumData.backgroundIDs.set(kFrameId, background, 1);

  const size_t zone = (size_t)6 * kW + 2;
  std::vector<uint8_t> active(px, 0);
  active[zone] = 1;
  std::vector<uint8_t> rom(px, 0);  // nothing lit

  GiveFrameADynamicZone(active, /*couche=*/2, {0x0333});
  Colorize_Framev2(rom.data(), kFrameId);
  CHECK_EQ(mySerum.frame32[zone], 0x0222);
  Colorize_Framev2(rom.data(), kFrameId, false, false,
                   /*replaceDynamicBlackContent=*/true);
  CHECK_EQ(mySerum.frame32[zone], 0x0333);
  // Outside the zone the background is untouched by the flag.
  CHECK_EQ(mySerum.frame32[zone + 1], 0x0222);

  GiveFrameADynamicZone(active, /*couche=*/2, {0});
  Colorize_Framev2(rom.data(), kFrameId, false, false, true);
  CHECK_EQ(mySerum.frame32[zone], 0x0222);
  TearDownFrame();
}

// Inverted text under FLAG_SCENE_REPLACE_DYNAMIC_BLACK: the glyph is the unlit
// pixel and the lit surround is mapped to black, so it is the unlit pixel that
// has to cast the shadow -- onto the holes either side of it, whichever way
// the raster reaches them -- and no shadow may cover the glyph itself.
static void Test_UnlitDynamicColourCastsItsShadow(void) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> bg(px, 0x0222);
  g_serumData.backgroundframes_v2.set(0, bg.data(), px);
  const std::vector<uint8_t> mask(px, 1);
  g_serumData.backgroundmask.set(kFrameId, mask.data(), px);
  const uint16_t background[1] = {0};
  g_serumData.backgroundIDs.set(kFrameId, background, 1);

  // hole, glyph, glyph, hole -- all inside the zone.
  const size_t first = (size_t)6 * kW + 2;
  std::vector<uint8_t> active(px, 0);
  std::vector<uint8_t> rom(px, 0);
  for (size_t i = first; i < first + 4; ++i) active[i] = 1;
  rom[first] = rom[first + 3] = 5;
  GiveFrameADynamicZone(active, /*couche=*/2, {0x0333});  // shade 5 is black

  std::vector<uint8_t> dir(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  std::vector<uint16_t> col(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  dir[2] = (1u << 3) | (1u << 7);  // right and left
  col[2] = 0x0444;
  g_serumData.dynashadowsdir.set(kFrameId, dir.data(), dir.size());
  g_serumData.dynashadowscol.set(kFrameId, col.data(), col.size());

  Colorize_Framev2(rom.data(), kFrameId, false, false,
                   /*replaceDynamicBlackContent=*/true);
  CHECK_EQ(mySerum.frame32[first], 0x0444);
  CHECK_EQ(mySerum.frame32[first + 1], 0x0333);
  CHECK_EQ(mySerum.frame32[first + 2], 0x0333);
  CHECK_EQ(mySerum.frame32[first + 3], 0x0444);

  // Without the flag the roles are the historical ones: the lit pixels are
  // the content, painted black, and it is they that cast the shadow.
  Colorize_Framev2(rom.data(), kFrameId);
  CHECK_EQ(mySerum.frame32[first], 0);
  CHECK_EQ(mySerum.frame32[first + 1], 0x0444);
  CHECK_EQ(mySerum.frame32[first + 2], 0x0444);
  CHECK_EQ(mySerum.frame32[first + 3], 0);
  TearDownFrame();
}

// A full-height rule beside the text must not change what the text does.
//
// The column group's row band is the rows it covers without a break, so a
// column running the height of the display stretches that band over the whole
// frame, drags the bottom line down to the last row, and the text sharing the
// group stops being recognized as text. im_185ve frames 506 and 507 show the
// same score beside the same divider -- dynamic in one, static in the other --
// and the thousands separators were filtered in one frame and not the other.
static void Test_AFullHeightRuleDoesNotDisturbTheText(void) {
  SetUpFrame(64, 32);
  BuildScoreWithComma(1);
  separatorMaskValid = false;
  const uint32_t withoutRule = DetectSeparators(64, 32);
  CHECK(withoutRule > 0);

  // Put a divider two columns to the right of the number, running top to
  // bottom, in the same shade.
  const uint32_t ruleX = g_commaBodyX + 14;
  for (uint32_t y = 0; y < 32; ++y) {
    Px(ruleX, y, 15, 0xffe0);
    sdDynaLayerMap[(size_t)y * 64 + ruleX] = 1;
  }
  separatorMaskValid = false;
  CHECK_EQ(DetectSeparators(64, 32), withoutRule);
  TearDownFrame();
}

// A stream of slightly different ROM frames that colorize to one picture must
// not make the extra plane move.
//
// The upscale does not read only the 32p picture: the preserving corner test
// consults the ROM frame, so the same picture upscales differently as the ROM
// frame underneath it changes. Here the colours come from the frame's own
// static content, so both ROM frames produce byte-identical 32p output while
// the shades behind one corner differ -- enough to change what the corner test
// decides, and enough to make the extra plane flicker on a static picture.
// Fills an index-based vector the way a load does; set() refuses those.
template <typename T>
static void FillIndexed(SparseVector<T>& v, const std::vector<T>& bytes,
                        size_t elementSize, uint32_t numElements) {
  struct MemReader {
    const uint8_t* p;
    size_t left;
    bool readExact(void* dst, size_t n) {
      if (n > left) return false;
      memcpy(dst, p, n);
      p += n;
      left -= n;
      return true;
    }
  } reader{(const uint8_t*)bytes.data(), bytes.size() * sizeof(T)};
  v.readFromCRomReader(elementSize, numElements, reader);
}

static void Test_UnchangedPictureKeepsItsExtraPlane(void) {
  SetUpColorization();
  upscaleExtraFromOriginal = true;
  isextrarequested = false;
  const size_t px = (size_t)kW * kCH;

  // A solid block, coloured from the frame rather than from the ROM.
  std::vector<uint16_t> colours(px, 0);
  for (uint32_t y = 8; y < 16; ++y)
    for (uint32_t x = 8; x < 16; ++x) colours[(size_t)y * kW + x] = 0xffff;
  g_serumData.cframes_v2.set(kFrameId, colours.data(), px);

  std::vector<uint8_t> romA(px, 0), romB(px, 0);
  for (uint32_t y = 8; y < 16; ++y)
    for (uint32_t x = 8; x < 16; ++x) {
      romA[(size_t)y * kW + x] = 15;
      romB[(size_t)y * kW + x] = 15;
    }
  // One shade behind a corner differs, which is what the corner test reads.
  romB[(size_t)9 * kW + 9] = 7;

  romFrameForUpscale = romA.data();
  extraPlaneReuseCount = 0;
  Colorize_Framev2(romA.data(), kFrameId);
  CHECK_EQ(extraPlaneReuseCount, 0);  // nothing to reuse yet
  CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
  std::vector<uint16_t> after(mySerum.frame64, mySerum.frame64 + px * 4);
  const std::vector<uint16_t> sd(mySerum.frame32, mySerum.frame32 + px);

  romFrameForUpscale = romB.data();
  Colorize_Framev2(romB.data(), kFrameId);
  CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
  CHECK_EQ(mySerum.width64, kW * 2);
  // The 32p picture is the same...
  for (size_t i = 0; i < px; ++i) CHECK_EQ(mySerum.frame32[i], sd[i]);
  // ...so the extra plane is the one already derived from it.
  CHECK_EQ(extraPlaneReuseCount, 1);
  unsigned moved = 0;
  for (size_t i = 0; i < px * 4; ++i)
    if (mySerum.frame64[i] != after[i]) ++moved;
  CHECK_EQ(moved, 0);

  // A picture that does change is derived again.
  for (uint32_t y = 8; y < 16; ++y) colours[(size_t)y * kW + 20] = 0xffff;
  g_serumData.cframes_v2.set(kFrameId, colours.data(), px);
  Colorize_Framev2(romB.data(), kFrameId);
  CHECK_EQ(extraPlaneReuseCount, 1);  // derived again, not reused
  unsigned changed = 0;
  for (size_t i = 0; i < px * 4; ++i)
    if (mySerum.frame64[i] != after[i]) ++changed;
  CHECK(changed > 0);

  // The plane belongs to this colorization. A load frees it, so the next one
  // must not be told there is a plane to keep -- its own first frame would
  // compare against a CRC taken from someone else's picture.
  TearDownFrame();
  CHECK(!lastUpscaledSdValid);
}

// A sprite's HD art is drawn into the extra plane after the composite, so the
// plane stops being a pure function of the SD picture and cannot be kept.
static void Test_HdSpriteArtBlocksReuse(void) {
  SetUpColorization();
  upscaleExtraFromOriginal = true;
  isextrarequested = false;
  const size_t px = (size_t)kW * kCH;

  std::vector<uint16_t> colours(px, 0);
  for (uint32_t y = 8; y < 16; ++y)
    for (uint32_t x = 8; x < 16; ++x) colours[(size_t)y * kW + x] = 0xffff;
  g_serumData.cframes_v2.set(kFrameId, colours.data(), px);

  std::vector<uint8_t> rom(px, 0);
  for (uint32_t y = 8; y < 16; ++y)
    for (uint32_t x = 8; x < 16; ++x) rom[(size_t)y * kW + x] = 15;
  romFrameForUpscale = rom.data();

  // One sprite, HD art all through, no dynamic pixels.
  const size_t spritePixels = (size_t)MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT;
  g_serumData.nsprites = 1;
  FillIndexed<uint8_t>(g_serumData.isextrasprite, {1}, 1, 1);
  const std::vector<uint8_t> opaque(spritePixels, 1);
  g_serumData.spriteoriginal_opaque.set(0, opaque.data(), spritePixels);
  const std::vector<uint16_t> art(spritePixels, 0x1234);
  g_serumData.spritecolored.set(0, art.data(), spritePixels);
  g_serumData.spritemask_extra_opaque.set(0, opaque.data(), spritePixels,
                                          &g_serumData.isextrasprite);
  g_serumData.spritecolored_extra.set(0, art.data(), spritePixels,
                                      &g_serumData.isextrasprite);

  extraPlaneReuseCount = 0;
  Colorize_Framev2(rom.data(), kFrameId);
  CHECK_EQ(extraPlaneReuseCount, 0);
  // The same picture again, with no sprite: kept, as the rule says.
  Colorize_Framev2(rom.data(), kFrameId);
  CHECK_EQ(extraPlaneReuseCount, 1);

  // Now a frame that draws HD sprite art over the plane.
  Colorize_Framev2(rom.data(), kFrameId);
  CHECK_EQ(extraPlaneReuseCount, 2);
  Colorize_Spritev2(rom.data(), 0, /*frx=*/2, /*fry=*/2, /*spx=*/0, /*spy=*/0,
                    /*wid=*/4, /*hei=*/4, kFrameId);
  CHECK_EQ(mySerum.frame64[2 * 2 * (kW * 2) + 2 * 2], 0x1234);

  // The next frame has the same SD picture, but the plane now holds that art,
  // so it must be derived again rather than kept.
  Colorize_Framev2(rom.data(), kFrameId);
  CHECK_EQ(extraPlaneReuseCount, 2);
  CHECK(mySerum.frame64[2 * 2 * (kW * 2) + 2 * 2] != 0x1234);
  TearDownFrame();
}

// The same SD picture can come from different frame IDs, and each ID draws its
// own HD artwork. So which frame the plane was derived from decides nothing:
// what matters is whether this frame composites HD content over it.
static void Test_HdStaticFrameIsNotReused(void) {
  SetUpColorization();
  upscaleExtraFromOriginal = true;
  // A colorization with HD statics is asked for its extra plane; the scaled
  // layer composites under it.
  isextrarequested = true;
  const size_t px = (size_t)kW * kCH;
  const uint32_t kPlain = kFrameId, kHdA = kFrameId + 1, kHdB = kFrameId + 2;

  // All three frames colorize to the same SD picture.
  std::vector<uint16_t> colours(px, 0);
  for (uint32_t y = 8; y < 16; ++y)
    for (uint32_t x = 8; x < 16; ++x) colours[(size_t)y * kW + x] = 0xffff;
  const std::vector<uint8_t> noMask(px, 0);
  const uint16_t noBackground[1] = {0xffff};
  for (uint32_t id : {kPlain, kHdA, kHdB}) {
    g_serumData.cframes_v2.set(id, colours.data(), px);
    g_serumData.backgroundmask.set(id, noMask.data(), px);
    g_serumData.backgroundIDs.set(id, noBackground, 1);
  }

  // Two of them carry HD artwork, and it differs; the third has none.
  std::vector<uint8_t> hasExtra(g_serumData.nframes, 0);
  hasExtra[kHdA] = 1;
  hasExtra[kHdB] = 1;
  FillIndexed<uint8_t>(g_serumData.isextraframe, hasExtra, 1,
                       g_serumData.nframes);
  const std::vector<uint16_t> hdA(px * 4, 0x0aaa), hdB(px * 4, 0x0bbb);
  g_serumData.cframes_v2_extra.set(kHdA, hdA.data(), px * 4,
                                   &g_serumData.isextraframe);
  g_serumData.cframes_v2_extra.set(kHdB, hdB.data(), px * 4,
                                   &g_serumData.isextraframe);

  std::vector<uint8_t> rom(px, 0);
  for (uint32_t y = 8; y < 16; ++y)
    for (uint32_t x = 8; x < 16; ++x) rom[(size_t)y * kW + x] = 15;
  romFrameForUpscale = rom.data();

  // A pixel outside the block, so it shows HD artwork rather than scaled
  // content.
  const size_t probe = (size_t)2 * (kW * 2) + 2;
  extraPlaneReuseCount = 0;

  Colorize_Framev2(rom.data(), kHdA);
  CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
  CHECK_EQ(mySerum.frame64[probe], 0x0aaa);
  const std::vector<uint16_t> sd(mySerum.frame32, mySerum.frame32 + px);

  // Another ID, the same SD picture, different artwork.
  Colorize_Framev2(rom.data(), kHdB);
  for (size_t i = 0; i < px; ++i) CHECK_EQ(mySerum.frame32[i], sd[i]);
  CHECK_EQ(mySerum.frame64[probe], 0x0bbb);

  // A frame with no HD content: its plane is the upscale of the SD picture
  // alone, so the artwork composited a moment ago must be gone.
  Colorize_Framev2(rom.data(), kPlain);
  CHECK(mySerum.frame64[probe] != 0x0bbb);
  CHECK(mySerum.frame64[probe] != 0x0aaa);

  // And back: after a plane that *was* derived, a frame with HD artwork still
  // composites it rather than keeping what the upscale left.
  Colorize_Framev2(rom.data(), kHdA);
  CHECK_EQ(mySerum.frame64[probe], 0x0aaa);

  // None of these frames may have kept a plane.
  CHECK_EQ(extraPlaneReuseCount, 0);
  TearDownFrame();
}

// An original-only dynamic set colours the 32p plane only: on a frame with HD
// artwork the 64p plane shows that artwork in its zone, while the other sets
// are still scaled over it. On a frame without HD artwork it is scaled like
// any other set, as there is nothing else to show.
static void Test_OriginalOnlySetShowsTheExtraPlane(void) {
  SetUpColorization();
  upscaleExtraFromOriginal = true;
  isextrarequested = true;
  const size_t px = (size_t)kW * kCH;
  const uint32_t kPlain = kFrameId, kHd = kFrameId + 1;

  // Set 1 in rows 4-7, set 2 in rows 20-23, columns 4-11; both lit.
  std::vector<uint8_t> active(px, 0), sets(px, 0), rom(px, 0);
  for (uint32_t y = 0; y < kCH; ++y) {
    for (uint32_t x = 4; x < 12; ++x) {
      const size_t i = (size_t)y * kW + x;
      if (y >= 4 && y < 8) sets[i] = 1;
      if (y >= 20 && y < 24) sets[i] = 2;
      active[i] = sets[i] != 0;
      rom[i] = active[i] ? 15 : 0;
    }
  }
  std::vector<uint16_t> colours((size_t)MAX_DYNA_SETS_PER_FRAME_V2 * 16, 0);
  for (int shade = 0; shade < 16; ++shade) {
    colours[1 * 16 + shade] = 0x1111;
    colours[2 * 16 + shade] = 0x2222;
  }
  const std::vector<uint16_t> statics(px, 0);
  const std::vector<uint8_t> noMask(px, 0);
  const uint16_t noBackground[1] = {0xffff};
  for (uint32_t id : {kPlain, kHd}) {
    g_serumData.cframes_v2.set(id, statics.data(), px);
    g_serumData.backgroundmask.set(id, noMask.data(), px);
    g_serumData.backgroundIDs.set(id, noBackground, 1);
    g_serumData.frameHasDynamic[id] = 1;
    g_serumData.dynamasks.set(id, sets.data(), px);
    g_serumData.dynamasks_active.set(id, active.data(), px);
    g_serumData.dyna4cols_v2.set(id, colours.data(), colours.size());
  }
  std::vector<uint8_t> hasExtra(g_serumData.nframes, 0);
  hasExtra[kHd] = 1;
  FillIndexed<uint8_t>(g_serumData.isextraframe, hasExtra, 1,
                       g_serumData.nframes);
  const std::vector<uint16_t> artwork(px * 4, 0x0aaa);
  g_serumData.cframes_v2_extra.set(kHd, artwork.data(), px * 4,
                                   &g_serumData.isextraframe);
  romFrameForUpscale = rom.data();

  // The middle of each zone on both planes.
  const auto sd = [](uint32_t y) {
    return mySerum.frame32[(size_t)y * kW + 8];
  };
  const auto hd = [](uint32_t y) {
    return mySerum.frame64[(size_t)(2 * y + 1) * (kW * 2) + 16];
  };

  Colorize_Framev2(rom.data(), kHd);
  CHECK_EQ(hd(5), 0x1111);
  CHECK_EQ(hd(21), 0x2222);

  g_serumData.originalOnlySets = {{kPlain, 1u << 1}, {kHd, 1u << 1}};
  Colorize_Framev2(rom.data(), kHd);
  CHECK_EQ(sd(5), 0x1111);
  CHECK_EQ(hd(5), 0x0aaa);
  CHECK_EQ(hd(21), 0x2222);
  CHECK_EQ(hd(12), 0x0aaa);

  Colorize_Framev2(rom.data(), kPlain);
  CHECK_EQ(hd(5), 0x1111);
  CHECK_EQ(hd(21), 0x2222);
  TearDownFrame();
}

// A colorization turns many slightly different ROM frames into one stable
// picture, often through different frame ids. Announcing each of them as a new
// frame makes the host re-render and re-send a picture it already has, and
// restarts anything keyed on a frame arriving.
static void Test_FinishedFrameAlreadyOnDisplay(void) {
  SetUpFrame(128, 32);
  const size_t px = (size_t)g_serumData.fwidth * g_serumData.fheight;
  mySerum.flags = FLAG_RETURNED_32P_FRAME_OK;
  mySerum.width32 = g_serumData.fwidth;
  mySerum.width64 = 0;
  memset(mySerum.frame32, 0, px * sizeof(uint16_t));
  mySerum.frame32[10] = 0x1234;
  // The rotation tables are the caller's copy, which a load allocates; the
  // frame fixture does not.
  const size_t rotWords = MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION;
  mySerum.rotations32 = (uint16_t*)calloc(rotWords, sizeof(uint16_t));
  mySerum.rotations64 = (uint16_t*)calloc(rotWords, sizeof(uint16_t));

  // Nothing has been reported yet, so the first frame is always news.
  lastReportedOutputValid = false;
  CHECK(!FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                         CurrentRotationCrc()));

  lastReportedOutputCrc = CurrentOutputCrc();
  lastReportedRotationCrc = CurrentRotationCrc();
  lastReportedOutputValid = true;

  // The same picture and the same rotations: the caller has it already.
  CHECK(FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                        CurrentRotationCrc()));

  // One pixel different is a different picture.
  mySerum.frame32[10] = 0x1235;
  CHECK(!FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                         CurrentRotationCrc()));
  mySerum.frame32[10] = 0x1234;
  CHECK(FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                        CurrentRotationCrc()));

  // The same picture that rotates differently still has to be announced, or
  // its colours would never start moving.
  mySerum.rotations32[0] = 4;
  mySerum.rotations32[1] = 100;
  CHECK(!FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                         CurrentRotationCrc()));
  mySerum.rotations32[0] = 0;
  mySerum.rotations32[1] = 0;
  CHECK(FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                        CurrentRotationCrc()));

  // A scene frame or a frame that fired a trigger is news whatever it looks
  // like.
  CHECK(!FinishedFrameIsAlreadyOnDisplay(false, CurrentOutputCrc(),
                                         CurrentRotationCrc()));

  // The 64p plane counts as well: a frame whose 32p picture repeats can still
  // differ at 64p, and which plane the caller reads is its choice.
  mySerum.flags = FLAG_RETURNED_32P_FRAME_OK | FLAG_RETURNED_64P_FRAME_OK;
  mySerum.width64 = g_serumData.fwidth * 2;
  memset(mySerum.frame64, 0, px * 4 * sizeof(uint16_t));
  lastReportedOutputCrc = CurrentOutputCrc();
  lastReportedRotationCrc = CurrentRotationCrc();
  CHECK(FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                        CurrentRotationCrc()));
  mySerum.frame64[7] = 0x0abc;
  CHECK(!FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                         CurrentRotationCrc()));

  // And what a scene left on the display ends the record: the next frame that
  // happens to match it must still be announced.
  mySerum.frame64[7] = 0;
  CHECK(FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                        CurrentRotationCrc()));
  ReportedOutputNoLongerOnDisplay();
  CHECK(!FinishedFrameIsAlreadyOnDisplay(true, CurrentOutputCrc(),
                                         CurrentRotationCrc()));
  free(mySerum.rotations32);
  free(mySerum.rotations64);
  mySerum.rotations32 = NULL;
  mySerum.rotations64 = NULL;
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// Test files
// ---------------------------------------------------------------------------

static void WriteTestFile(const std::filesystem::path& path,
                          const std::vector<uint8_t>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write((const char*)bytes.data(), (std::streamsize)bytes.size());
}

// ---------------------------------------------------------------------------
// scaling.txt, the per-colorization override
// ---------------------------------------------------------------------------

// The value libserum reports is the one a host passes to libframeutil to scale
// the same way, so the two have to keep the same numbering -- and libserum's
// Scale2x is libframeutil's Scale2xPreserve, not its reference Scale2x.
static void Test_AlgorithmMatchesLibframeutil(void) {
  SetUpFrame();
  CHECK_EQ(SERUM_SCALING_SCALE2X,
           (int)FrameUtil::ScalingAlgorithm::Scale2xPreserve);
  CHECK_EQ(SERUM_SCALING_LINE_DOUBLING,
           (int)FrameUtil::ScalingAlgorithm::LineDoubling);
  runtimeScalingAlgorithm = SERUM_SCALING_LINE_DOUBLING;
  CHECK_EQ((int)RuntimeScalingAlgorithm(),
           (int)FrameUtil::ScalingAlgorithm::LineDoubling);
  runtimeScalingAlgorithm = SERUM_SCALING_SCALE2X;
  CHECK_EQ((int)RuntimeScalingAlgorithm(),
           (int)FrameUtil::ScalingAlgorithm::Scale2xPreserve);
  // Anything else is out of range and renders as the default rather than as
  // whatever libframeutil has at that value.
  runtimeScalingAlgorithm = 0;
  CHECK_EQ((int)RuntimeScalingAlgorithm(),
           (int)FrameUtil::ScalingAlgorithm::Scale2xPreserve);
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// SparseVector, the storage every vector in a colorization sits on
// ---------------------------------------------------------------------------

// What goes in comes out, for an element that was set and for one that never
// was -- the latter reads back as the no-data signature rather than as absent,
// which is what lets the render path index it unconditionally.
static void Test_SparseVectorRoundTrip(void) {
  SparseVector<uint16_t> v(0);
  const uint16_t a[4] = {1, 2, 3, 4};
  const uint16_t b[4] = {9, 8, 7, 6};
  v.set(0, a, 4);
  v.set(2, b, 4);
  CHECK(v.hasData(0));
  CHECK(v.hasData(2));
  CHECK(!v.hasData(1));
  for (int i = 0; i < 4; ++i) {
    CHECK_EQ(v[0][i], a[i]);
    CHECK_EQ(v[2][i], b[i]);
    CHECK_EQ(v[1][i], 0);
  }
}

// An element whose payload is entirely the no-data signature is not stored at
// all: that is the whole point of the structure, and a colorization is mostly
// such elements.
static void Test_SparseVectorDropsEmptyPayloads(void) {
  SparseVector<uint8_t> v(0);
  const uint8_t empty[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  const uint8_t filled[8] = {0, 0, 1, 0, 0, 0, 0, 0};
  v.set(5, empty, 8);
  v.set(6, filled, 8);
  CHECK(!v.hasData(5));
  CHECK(v.hasData(6));
  CHECK_EQ(v[6][2], 1);
}

// A vector parented to another only stores an element where the parent has
// one. dynamasks_extra hangs off isextraframe this way, so a frame with no
// extra content costs nothing.
static void Test_SparseVectorParentGating(void) {
  SparseVector<uint8_t> parent(0);
  const uint8_t on[1] = {1};
  parent.set(3, on, 1);

  SparseVector<uint8_t> child(0);
  const uint8_t payload[4] = {7, 7, 7, 7};
  child.set(3, payload, 4, &parent);
  child.set(4, payload, 4, &parent);  // parent has nothing for 4
  CHECK(child.hasData(3));
  CHECK(!child.hasData(4));
  CHECK_EQ(child[3][0], 7);
}

// Values are packed to the fewest bits that can hold them, and must survive it
// exactly. dynamasks is constructed this way -- no-data 255, compressed, value
// packed -- and a normalization to 0/1 here would flatten every dynamic mask
// into "is there a zone", losing which of the four colour sets each pixel uses.
static void Test_SparseVectorValuePackingIsExact(void) {
  SparseVector<uint8_t> v(255, false, true, true, 0, 1);
  uint8_t payload[16];
  for (int i = 0; i < 16; ++i) payload[i] = (uint8_t)i;  // needs four bits
  v.set(1, payload, 16);
  for (int i = 0; i < 16; ++i) CHECK_EQ(v[1][i], (uint8_t)i);

  // Two bits' worth, the width a dynamic mask actually uses.
  uint8_t couches[16];
  for (int i = 0; i < 16; ++i) couches[i] = (uint8_t)(i % 4);
  v.set(2, couches, 16);
  for (int i = 0; i < 16; ++i) CHECK_EQ(v[2][i], (uint8_t)(i % 4));

  // And a payload too wide to pack still round-trips, unpacked.
  uint8_t wide[16];
  for (int i = 0; i < 16; ++i) wide[i] = (uint8_t)(i * 16);
  v.set(3, wide, 16);
  for (int i = 0; i < 16; ++i) CHECK_EQ(v[3][i], (uint8_t)(i * 16));
}

// uint16_t vectors -- the colorized frames themselves -- are never value
// packed, and must come back bit for bit.
static void Test_SparseVectorWideValuesRoundTrip(void) {
  SparseVector<uint16_t> w(0);
  uint16_t wide[8] = {0, 1, 255, 256, 4095, 4096, 65534, 65535};
  w.set(1, wide, 8);
  for (int i = 0; i < 8; ++i) CHECK_EQ(w[1][i], wide[i]);
}

// Frames of 512 colours that change in a few places from one to the next, the
// way the frames of a scene do: hard to compress alone, easy as a difference.
static std::vector<std::vector<uint16_t>> SimilarFrames(size_t count) {
  std::vector<std::vector<uint16_t>> frames(count, std::vector<uint16_t>(512));
  uint32_t seed = 12345;
  for (auto& v : frames[0]) {
    seed = seed * 1664525u + 1013904223u;
    v = (uint16_t)(seed >> 16);
  }
  for (size_t f = 1; f < count; ++f) {
    frames[f] = frames[f - 1];
    for (int k = 0; k < 6; ++k) {
      seed = seed * 1664525u + 1013904223u;
      frames[f][(seed >> 8) % 512] = (uint16_t)(seed >> 16);
    }
  }
  return frames;
}

// Elements stored as the difference to another element read back the values
// they were stored with: right after storing, with caches that hold none of
// the chain, and at the end of a long chain read first.
static void Test_SparseVectorDifferencesReadBackTheValues(void) {
  const auto frames = SimilarFrames(40);
  SparseVector<uint16_t> v(0, false, true);
  for (uint32_t f = 0; f < frames.size(); ++f) v.set(f, frames[f].data(), 512);
  std::vector<std::pair<uint32_t, uint32_t>> chain;
  for (uint32_t f = 1; f < frames.size(); ++f) chain.emplace_back(f, f - 1);
  CHECK_EQ(v.storeAsDifferences(chain), frames.size() - 1);
  CHECK(!v.isStoredAsDifference(0));
  CHECK(v.isStoredAsDifference(39));
  CHECK(v.differenceBases() == chain);
  // Last first: every base has to be applied.
  CHECK(memcmp(v[39], frames[39].data(), 1024) == 0);
  for (uint32_t f = 0; f < frames.size(); ++f)
    CHECK(memcmp(v[f], frames[f].data(), 1024) == 0);
  // The same from an archive, with no cache filled.
  const auto copy = [&v](SparseVector<uint16_t>& to) {
    std::stringstream stream;
    {
      cereal::PortableBinaryOutputArchive out(stream);
      out(v);
    }
    cereal::PortableBinaryInputArchive in(stream);
    in(to);
  };
  SparseVector<uint16_t> loaded(0, false, true);
  copy(loaded);
  loaded.setDifferenceBases(v.differenceBases());
  for (uint32_t f : {20u, 39u, 1u, 0u, 38u})
    CHECK(memcmp(loaded[f], frames[f].data(), 1024) == 0);
  // Without the bases the payloads are the differences.
  SparseVector<uint16_t> bare(0, false, true);
  copy(bare);
  CHECK(memcmp(bare[39], frames[39].data(), 1024) != 0);
}

// An element is stored as a difference only where that makes the payloads
// smaller: not while it shares its payload with another element (which keeps
// it, so it costs nothing), not when its values are the base's, not twice,
// and not with a base that leads back to it; nothing in a vector without
// compression.
static void Test_SparseVectorDifferencesKeepSharedPayloads(void) {
  const auto frames = SimilarFrames(3);
  SparseVector<uint16_t> v(0, false, true);
  v.set(1, frames[0].data(), 512);
  v.set(2, frames[1].data(), 512);
  v.set(3, frames[1].data(), 512);  // the same as 2
  v.set(4, frames[0].data(), 512);  // the same as 1
  CHECK_EQ(v.storeAsDifferences({{2, 1}, {3, 1}, {4, 1}}), 0u);
  CHECK(!v.hasDifferences());
  // 2 alone has its payload now.
  v.set(3, frames[2].data(), 512);
  CHECK_EQ(v.storeAsDifferences({{2, 1}, {2, 1}, {1, 2}, {3, 2}, {4, 1}}), 2u);
  CHECK(v.isStoredAsDifference(2));
  CHECK(!v.isStoredAsDifference(1));  // its base leads back to it
  CHECK(v.isStoredAsDifference(3));   // on 2, a difference itself
  CHECK(!v.isStoredAsDifference(4));  // its values are the base's
  CHECK(v.differenceBases() ==
        (std::vector<std::pair<uint32_t, uint32_t>>{{2, 1}, {3, 2}}));
  for (uint32_t id : {1u, 4u})
    CHECK(memcmp(v[id], frames[0].data(), 1024) == 0);
  CHECK(memcmp(v[2], frames[1].data(), 1024) == 0);
  CHECK(memcmp(v[3], frames[2].data(), 1024) == 0);
  // Set again, an element is stored whole.
  v.set(3, frames[0].data(), 512);
  CHECK(!v.isStoredAsDifference(3));
  CHECK(memcmp(v[3], frames[0].data(), 1024) == 0);

  SparseVector<uint16_t> plain(0);
  plain.set(1, frames[0].data(), 512);
  plain.set(2, frames[1].data(), 512);
  CHECK_EQ(plain.storeAsDifferences({{2, 1}}), 0u);
}

// Bases read from an archive that name the element itself or lead back to it
// are refused.
static void Test_SparseVectorDifferenceBasesWithoutCycles(void) {
  SparseVector<uint16_t> v(0, false, true);
  bool threw = false;
  try {
    v.setDifferenceBases({{1, 1}});
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    v.setDifferenceBases({{1, 2}, {2, 3}, {3, 1}});
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(!v.hasDifferences());
  v.setDifferenceBases({{1, 2}, {2, 3}, {5, 3}});
  CHECK(v.isStoredAsDifference(5));
  CHECK(!v.isStoredAsDifference(3));
}

// ---------------------------------------------------------------------------
// Colour rotations
// ---------------------------------------------------------------------------

// One rotation in slot 0: four colours, 10 ms apart. A pixel tagged with the
// slot advances; a pixel tagged 0xffff never does.
static void Test_RotationAdvancesTaggedPixelsOnly(void) {
  SetUpFrame(kW, 32);
  mySerum.flags = FLAG_RETURNED_32P_FRAME_OK;
  mySerum.rotations32 = (uint16_t*)calloc(
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION, sizeof(uint16_t));
  mySerum.rotations64 = (uint16_t*)calloc(
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION, sizeof(uint16_t));
  mySerum.rotations32[0] = 4;   // four colours
  mySerum.rotations32[1] = 10;  // every 10 ms
  for (int i = 0; i < 4; ++i)
    mySerum.rotations32[2 + i] = (uint16_t)(0x100 + i);

  const size_t px = (size_t)kW * kH;
  for (size_t i = 0; i < px; ++i) {
    mySerum.rotationsinframe32[i * 2] = 0xffff;
    mySerum.rotationsinframe32[i * 2 + 1] = 0xffff;
  }
  mySerum.rotationsinframe32[0] = 0;  // pixel 0 is in slot 0, at offset 0
  mySerum.rotationsinframe32[1] = 0;
  mySerum.frame32[0] = 0x100;
  mySerum.frame32[1] = 0xDEAD;  // untagged, must not move

  colorshiftinittime32[0] = 0;  // long overdue
  colorshifts32[0] = 0;
  Serum_ApplyRotationsv2();

  CHECK_EQ(mySerum.frame32[0], 0x101);
  CHECK_EQ(mySerum.frame32[1], 0xDEAD);
  CHECK_EQ(colorshifts32[0], 1);
  TearDownFrame();
}

// The shift wraps at the rotation's length rather than running off the end of
// the colour list.
static void Test_RotationWrapsAtItsLength(void) {
  SetUpFrame(kW, 32);
  mySerum.flags = FLAG_RETURNED_32P_FRAME_OK;
  mySerum.rotations32 = (uint16_t*)calloc(
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION, sizeof(uint16_t));
  mySerum.rotations64 = (uint16_t*)calloc(
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION, sizeof(uint16_t));
  mySerum.rotations32[0] = 3;
  mySerum.rotations32[1] = 1;
  for (int i = 0; i < 3; ++i)
    mySerum.rotations32[2 + i] = (uint16_t)(0x200 + i);
  const size_t px = (size_t)kW * kH;
  for (size_t i = 0; i < px; ++i) mySerum.rotationsinframe32[i * 2] = 0xffff;
  mySerum.rotationsinframe32[0] = 0;
  mySerum.rotationsinframe32[1] = 0;

  colorshifts32[0] = 2;
  for (int step = 0; step < 4; ++step) {
    colorshiftinittime32[0] = 0;
    Serum_ApplyRotationsv2();
    CHECK(colorshifts32[0] < 3);
    CHECK(mySerum.frame32[0] >= 0x200 && mySerum.frame32[0] <= 0x202);
  }
  TearDownFrame();
}

// A slot with no colours, or no delay, is not a rotation and must not be
// reported as one due next.
static void Test_EmptyRotationSlotIsNotDueNext(void) {
  SetUpFrame();
  mySerum.rotations32 = (uint16_t*)calloc(
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION, sizeof(uint16_t));
  mySerum.rotations64 = (uint16_t*)calloc(
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION, sizeof(uint16_t));
  CHECK_EQ(Calc_Next_Rotationv2(1000), 0);

  mySerum.rotations32[0] = 4;
  mySerum.rotations32[1] = 0;  // no delay: still not a rotation
  CHECK_EQ(Calc_Next_Rotationv2(1000), 0);

  mySerum.rotations32[1] = 25;
  colorrotnexttime32[0] = 1200;
  CHECK_EQ(Calc_Next_Rotationv2(1000), 200);
  TearDownFrame();
}

// ---------------------------------------------------------------------------
// Rotations and dynamic content
//
// A rotating background (stars) under a dynamic zone whose glyph has a colour
// that is one of the rotation's colours, and a dynamic shadow above and below
// the glyph. Only the background moves: dynamic content is coloured from its
// set and a shadow is a flat colour, whatever colours the frame's rotations
// name. afm_113b frames 16 to 77 are this picture: white high-score digits
// over a sky whose stars rotate through white.
// ---------------------------------------------------------------------------

static const uint16_t kStarA = 0x0222, kStarB = 0x0333;  // the rotation
static const uint16_t kGlyphShadow = 0x0444;
static const uint32_t kGlyphX = 5, kGlyphY = 6;
static const uint32_t kStarX = 20, kStarY = 20;  // background, far from it

enum RotationRequest { kRequest32, kRequest64, kRequestBoth };

static void RenderGlyphOverRotatingBackground(RotationRequest request) {
  SetUpColorization();
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> bg(px, kStarA);
  g_serumData.backgroundframes_v2.set(0, bg.data(), px);
  const std::vector<uint8_t> mask(px, 1);
  g_serumData.backgroundmask.set(kFrameId, mask.data(), px);
  const uint16_t background[1] = {0};
  g_serumData.backgroundIDs.set(kFrameId, background, 1);

  // A 3x3 zone, lit in the middle only; the glyph takes the rotation's
  // second colour from its set.
  std::vector<uint8_t> active(px, 0);
  for (uint32_t y = kGlyphY - 1; y <= kGlyphY + 1; ++y)
    for (uint32_t x = kGlyphX - 1; x <= kGlyphX + 1; ++x)
      active[(size_t)y * kW + x] = 1;
  std::vector<uint16_t> shadeToColour(16, 0);
  shadeToColour[5] = kStarB;
  GiveFrameADynamicZone(active, /*couche=*/0, shadeToColour);
  std::vector<uint8_t> dir(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  std::vector<uint16_t> col(MAX_DYNA_SETS_PER_FRAME_V2, 0);
  // Above, a pixel the raster has rendered already, and below, one it has
  // not reached yet.
  dir[0] = (1u << 1) | (1u << 5);
  col[0] = kGlyphShadow;
  g_serumData.dynashadowsdir.set(kFrameId, dir.data(), dir.size());
  g_serumData.dynashadowscol.set(kFrameId, col.data(), col.size());

  const size_t tableSize = MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION;
  std::vector<uint16_t> table(tableSize, 0);
  table[0] = 2;   // two colours
  table[1] = 10;  // every 10 ms
  table[2] = kStarA;
  table[3] = kStarB;
  g_serumData.colorrotations_v2.reserve(tableSize);
  g_serumData.colorrotations_v2_extra.reserve(tableSize);
  g_serumData.colorrotations_v2.set(kFrameId, table.data(), tableSize);
  g_serumData.BuildColorRotationLookup();
  mySerum.rotations32 = (uint16_t*)calloc(tableSize, sizeof(uint16_t));
  mySerum.rotations64 = (uint16_t*)calloc(tableSize, sizeof(uint16_t));
  memcpy(mySerum.rotations32, table.data(), tableSize * sizeof(uint16_t));
  memcpy(mySerum.rotations64, table.data(), tableSize * sizeof(uint16_t));

  upscaleExtraFromOriginal = request != kRequest32;
  originalPlaneRequestedByCaller = request != kRequest64;
  // What an earlier frame left behind, or the allocation on the first frame:
  // an entry nothing writes would name slot 0.
  memset(mySerum.rotationsinframe32, 0, px * 2 * sizeof(uint16_t));
  memset(mySerum.rotationsinframe64, 0, px * 8 * sizeof(uint16_t));
  memset(colorshifts32, 0, sizeof(colorshifts32));
  memset(colorshifts64, 0, sizeof(colorshifts64));

  g_rom.assign(px, 0);
  g_rom[(size_t)kGlyphY * kW + kGlyphX] = 5;
  romFrameForUpscale = g_rom.data();
  Colorize_Framev2(g_rom.data(), kFrameId);
}

// One rotation step on both planes, however long ago the last one was.
static void StepGlyphRotation(void) {
  colorshiftinittime32[0] = 0;
  colorshiftinittime64[0] = 0;
  Serum_ApplyRotationsv2();
}

static void Test_DynamicContentAndItsShadowDoNotRotate32(void) {
  RenderGlyphOverRotatingBackground(kRequest32);
  CHECK(mySerum.flags & FLAG_RETURNED_32P_FRAME_OK);
  const size_t glyph = (size_t)kGlyphY * kW + kGlyphX;
  const size_t above = glyph - kW, below = glyph + kW;
  const size_t star = (size_t)kStarY * kW + kStarX;
  CHECK_EQ(mySerum.frame32[glyph], kStarB);
  CHECK_EQ(mySerum.frame32[above], kGlyphShadow);
  CHECK_EQ(mySerum.frame32[below], kGlyphShadow);
  CHECK_EQ(mySerum.frame32[star], kStarA);
  CHECK_EQ(mySerum.rotationsinframe32[glyph * 2], 0xffff);
  CHECK_EQ(mySerum.rotationsinframe32[above * 2], 0xffff);
  CHECK_EQ(mySerum.rotationsinframe32[above * 2 + 1], 0xffff);
  CHECK_EQ(mySerum.rotationsinframe32[below * 2], 0xffff);
  CHECK_EQ(mySerum.rotationsinframe32[below * 2 + 1], 0xffff);
  CHECK_EQ(mySerum.rotationsinframe32[star * 2], 0);
  // Every pixel is either the background, in the rotation, or not in one.
  const size_t px = (size_t)kW * kCH;
  unsigned rotating = 0;
  for (size_t i = 0; i < px; ++i)
    if (mySerum.rotationsinframe32[i * 2] != 0xffff) ++rotating;
  CHECK_EQ(rotating, px - 3);

  for (int step = 1; step <= 4; ++step) {
    StepGlyphRotation();
    CHECK_EQ(mySerum.frame32[glyph], kStarB);
    CHECK_EQ(mySerum.frame32[above], kGlyphShadow);
    CHECK_EQ(mySerum.frame32[below], kGlyphShadow);
    CHECK_EQ(mySerum.frame32[star], (step & 1) ? kStarB : kStarA);
  }
  TearDownFrame();
}

// The upscaled plane, for a caller that asked for it alone and for one that
// asked for both: the glyph's 2x2 block and the shadows generated around it
// stand still while the background behind them rotates.
static void CheckUpscaledGlyphDoesNotRotate(RotationRequest request) {
  RenderGlyphOverRotatingBackground(request);
  CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
  const uint32_t w = kW * 2;
  const size_t px = (size_t)w * kCH * 2;
  const std::vector<uint16_t> first(mySerum.frame64, mySerum.frame64 + px);
  unsigned glyph = 0, shadow = 0;
  for (size_t i = 0; i < px; ++i) {
    if (first[i] == kStarA) {
      CHECK_EQ(mySerum.rotationsinframe64[i * 2], 0);
      continue;
    }
    // Not the background: the glyph, a shadow, or a frame corner the
    // upscale rounded away.
    if (first[i] == kStarB) ++glyph;
    if (first[i] == kGlyphShadow) ++shadow;
    CHECK_EQ(mySerum.rotationsinframe64[i * 2], 0xffff);
  }
  CHECK_EQ(glyph, 4);
  CHECK(shadow > 0);
  CHECK_EQ(first[(size_t)(kGlyphY * 2) * w + kGlyphX * 2], kStarB);

  for (int step = 1; step <= 4; ++step) {
    StepGlyphRotation();
    for (size_t i = 0; i < px; ++i) {
      if (first[i] == kStarA)
        CHECK_EQ(mySerum.frame64[i], (step & 1) ? kStarB : kStarA);
      else
        CHECK_EQ(mySerum.frame64[i], first[i]);
    }
    if (request == kRequestBoth) {
      const size_t at = (size_t)kGlyphY * kW + kGlyphX;
      CHECK_EQ(mySerum.frame32[at], kStarB);
      CHECK_EQ(mySerum.frame32[at - kW], kGlyphShadow);
      CHECK_EQ(mySerum.frame32[at + kW], kGlyphShadow);
      CHECK_EQ(mySerum.frame32[(size_t)kStarY * kW + kStarX],
               (step & 1) ? kStarB : kStarA);
    }
  }
  TearDownFrame();
}

static void Test_DynamicContentAndItsShadowDoNotRotate64(void) {
  CheckUpscaledGlyphDoesNotRotate(kRequest64);
}

static void Test_DynamicContentAndItsShadowDoNotRotateBoth(void) {
  CheckUpscaledGlyphDoesNotRotate(kRequestBoth);
}

// ---------------------------------------------------------------------------
// Loading a synthetic colorization
//
// The tests build their colorizations as the bytes of a cROM, the layout the
// editor's source data had. libserum loads cROMc files only, so these are
// handed to it through a Serum_Colorization_Source: Serum_LoadFromSource() for
// a load, Serum_ConcentrateFromSource() for the cROMc that Serum_Load() reads.
// ---------------------------------------------------------------------------

namespace source {

// A Serum_Colorization_Source that serves the blocks of a cROM held in memory
// (header revision 20 or later), as an authoring tool would serve its own
// data.
struct CromSource {
  struct Block {
    size_t offset = 0;
    size_t elementBytes = 0;
    // Format version 0: 8-bit sprite IDs, handed out widened.
    bool narrowSprites = false;
  };

  std::vector<uint8_t> crom;
  Serum_Colorization_Source source{};
  Block blocks[SERUM_BLOCK_COUNT];
  std::vector<uint8_t> settings;

  template <typename T>
  T At(size_t offset) const {
    T value;
    memcpy(&value, crom.data() + offset, sizeof(T));
    return value;
  }

  bool Parse() {
    size_t pos = 0;
    memcpy(source.romName, crom.data(), 64);
    pos += 64;
    const uint32_t sizeheader = At<uint32_t>(pos);
    pos += 4;
    if (sizeheader < 20 * sizeof(uint32_t)) return false;
    source.width = At<uint32_t>(pos);
    source.height = At<uint32_t>(pos + 4);
    source.widthExtra = At<uint32_t>(pos + 8);
    source.heightExtra = At<uint32_t>(pos + 12);
    source.frames = At<uint32_t>(pos + 16);
    source.colors = At<uint32_t>(pos + 20);
    source.comparisonMasks = At<uint32_t>(pos + 24);
    source.sprites = At<uint32_t>(pos + 28);
    source.backgrounds = At<uint16_t>(pos + 32);
    pos += 34;
    source.is256x64 = At<int32_t>(pos) != 0;
    pos += 4;
    uint32_t formatVersion = 0;
    source.spritesPerFrame = LEGACY_SPRITES_PER_FRAME;
    if (sizeheader >= 21 * sizeof(uint32_t)) {
      formatVersion = At<uint32_t>(pos);
      pos += 4;
      if (formatVersion >= 1) {
        source.spritesPerFrame = At<uint32_t>(pos);
        pos += 4;
      }
    }
    const size_t plane = (size_t)source.width * source.height;
    const size_t extra = (size_t)source.widthExtra * source.heightExtra;
    const size_t native = source.is256x64 ? extra : plane;
    const size_t sprite = (size_t)MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT;
    const size_t c = source.colors;
    const size_t s = source.spritesPerFrame;
    const uint32_t F = source.frames, M = source.comparisonMasks,
                   S = source.sprites, B = source.backgrounds;
    struct Entry {
      Serum_Block block;
      size_t bytes;
      uint32_t count;
    };
    const Entry entries[] = {
        {SERUM_BLOCK_FRAME_HASH, 4, F},
        {SERUM_BLOCK_FRAME_SHAPE_MODE, 1, F},
        {SERUM_BLOCK_FRAME_MASK_ID, 1, F},
        {SERUM_BLOCK_COMPARISON_MASK, native, M},
        {SERUM_BLOCK_FRAME_HAS_EXTRA, 1, F},
        {SERUM_BLOCK_FRAME_COLORS, 2 * plane, F},
        {SERUM_BLOCK_FRAME_COLORS_EXTRA, 2 * extra, F},
        {SERUM_BLOCK_FRAME_DYNAMIC_MASK, plane, F},
        {SERUM_BLOCK_FRAME_DYNAMIC_MASK_EXTRA, extra, F},
        {SERUM_BLOCK_FRAME_DYNAMIC_COLORS, 2 * 32 * c, F},
        {SERUM_BLOCK_FRAME_DYNAMIC_COLORS_EXTRA, 2 * 32 * c, F},
        {SERUM_BLOCK_SPRITE_HAS_EXTRA, 1, S},
        {SERUM_BLOCK_FRAME_SPRITES, formatVersion >= 1 ? 2 * s : s, F},
        {SERUM_BLOCK_SPRITE_ORIGINAL, sprite, S},
        {SERUM_BLOCK_SPRITE_COLORS, 2 * sprite, S},
        {SERUM_BLOCK_SPRITE_MASK_EXTRA, sprite, S},
        {SERUM_BLOCK_SPRITE_COLORS_EXTRA, 2 * sprite, S},
        {SERUM_BLOCK_FRAME_ACTIVE, 1, F},
        {SERUM_BLOCK_FRAME_ROTATIONS, 2 * 64 * 4, F},
        {SERUM_BLOCK_FRAME_ROTATIONS_EXTRA, 2 * 64 * 4, F},
        {SERUM_BLOCK_SPRITE_DETECTION_DWORDS, 4 * 4, S},
        {SERUM_BLOCK_SPRITE_DETECTION_POSITIONS, 2 * 4, S},
        {SERUM_BLOCK_SPRITE_DETECTION_AREAS, 2 * 4 * 4, S},
        {SERUM_BLOCK_FRAME_TRIGGER, 4, F},
        {SERUM_BLOCK_FRAME_SPRITE_BOUNDS, 2 * s * 4, F},
        {SERUM_BLOCK_BACKGROUND_HAS_EXTRA, 1, B},
        {SERUM_BLOCK_BACKGROUND_COLORS, 2 * plane, B},
        {SERUM_BLOCK_BACKGROUND_COLORS_EXTRA, 2 * extra, B},
        {SERUM_BLOCK_FRAME_BACKGROUND_ID, 2, F},
        {SERUM_BLOCK_FRAME_BACKGROUND_MASK, plane, F},
        {SERUM_BLOCK_FRAME_BACKGROUND_MASK_EXTRA, extra, F},
        {SERUM_BLOCK_FRAME_SHADOW_DIRECTIONS, 32, F},
        {SERUM_BLOCK_FRAME_SHADOW_COLORS, 2 * 32, F},
        {SERUM_BLOCK_FRAME_SHADOW_DIRECTIONS_EXTRA, 32, F},
        {SERUM_BLOCK_FRAME_SHADOW_COLORS_EXTRA, 2 * 32, F},
        {SERUM_BLOCK_SPRITE_DYNAMIC_COLORS, 2 * 9 * c, S},
        {SERUM_BLOCK_SPRITE_DYNAMIC_COLORS_EXTRA, 2 * 9 * c, S},
        {SERUM_BLOCK_SPRITE_DYNAMIC_MASK, sprite, S},
        {SERUM_BLOCK_SPRITE_DYNAMIC_MASK_EXTRA, sprite, S},
        {SERUM_BLOCK_SPRITE_SHAPE_MODE, 1, S},
    };
    for (const Entry& entry : entries) {
      Block& block = blocks[entry.block];
      block.offset = pos;
      block.elementBytes = entry.bytes;
      block.narrowSprites =
          entry.block == SERUM_BLOCK_FRAME_SPRITES && formatVersion == 0;
      pos += entry.bytes * entry.count;
      if (pos > crom.size()) return false;
    }
    if (crom.size() - pos >= 8 && At<uint32_t>(pos) == kCromSettingsMagic) {
      // A payload cut short is handed over as far as it goes, for libserum
      // to refuse.
      const size_t size =
          std::min<size_t>(At<uint32_t>(pos + 4), crom.size() - pos - 8);
      settings.assign(crom.begin() + pos + 8, crom.begin() + pos + 8 + size);
    }
    source.settings = settings.empty() ? nullptr : settings.data();
    source.settingsSize = settings.size();
    source.userData = this;
    source.fill = &Fill;
    return true;
  }

  static void SERUM_CALLBACK Fill(void* userData, Serum_Block block,
                                  uint32_t index, void* out, size_t size) {
    const CromSource& self = *static_cast<CromSource*>(userData);
    const Block& b = self.blocks[block];
    const uint8_t* element =
        self.crom.data() + b.offset + index * b.elementBytes;
    if (b.narrowSprites) {
      uint16_t* wide = static_cast<uint16_t*>(out);
      for (size_t i = 0; i < size / 2; ++i)
        wide[i] = element[i] == 255 ? SERUM_NO_SPRITE : element[i];
      return;
    }
    CHECK_EQ(size, b.elementBytes);
    memcpy(out, element, size);
  }
};

// Loads the colorization of the cROM bytes through Serum_LoadFromSource(),
// with the scenes of the pup.csv at csvPath when one is given. NULL also when
// the bytes are not a cROM CromSource can parse.
static Serum_Frame_Struc* LoadCrom(const std::vector<uint8_t>& crom,
                                   uint8_t flags, const char* csvPath = NULL) {
  CromSource source;
  source.crom = crom;
  if (!source.Parse()) {
    Serum_Dispose();
    return NULL;
  }
  return Serum_LoadFromSource(&source.source, csvPath, flags);
}

// Writes the cROMc of the cROM bytes through Serum_ConcentrateFromSource() to
// <dir>/<rom>/<rom>.cROMc, where Serum_Load(dir, rom, ...) finds it. With a
// csvPath the scenes of that pup.csv go into the cROMc, as an editor puts the
// scenes of a project into its export: the colorization is loaded with them
// and the cROMc written from what is loaded.
static bool WriteCromc(const std::vector<uint8_t>& crom,
                       const std::filesystem::path& dir, const char* rom,
                       const char* csvPath = NULL) {
  std::filesystem::create_directories(dir / rom);
  const std::filesystem::path target =
      dir / rom / (std::string(rom) + ".cROMc");
  if (csvPath) {
    const bool written =
        LoadCrom(crom, FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES,
                 csvPath) != NULL &&
        SaveConcentrateTo(target.string());
    Serum_Dispose();
    return written;
  }
  CromSource source;
  source.crom = crom;
  if (!source.Parse()) return false;
  return Serum_ConcentrateFromSource(&source.source, target.string().c_str());
}

}  // namespace source

// ---------------------------------------------------------------------------
// is256x64 projects
//
// A cROM whose ROM frame is 256x64 while its header describes a 128x32
// original plane and a 256x64 extra plane. libserum renders the 256x64 plane
// only; what the file stores for the 128x32 one is loaded and never used, and
// the synthetic project gives it colours of its own (0x08xx, 0x2xxx, 0xDxxx,
// 0xE0xx, 0x01xx, 0xF000) so that any of it reaching the output shows.
// These go through Serum_LoadFromSource(), and through Serum_Load() on the
// cROMc Serum_ConcentrateFromSource() writes to a temporary directory, so they
// cover the block loader, the concentrate round trip and the public colorize
// call rather than a hand-built g_serumData.
// ---------------------------------------------------------------------------

namespace n256 {

static const uint32_t kNW = 256, kNH = 64, kNPx = kNW * kNH;  // ROM frame
static const uint32_t kOW = 128, kOH = 32, kOPx = kOW * kOH;  // original plane
static const uint32_t kSprPx = MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT;
static const uint32_t kColors = 4;
static const char* const kRom = "n256tst";
static const uint8_t kT = 255;  // transparent sprite pixel

enum : uint32_t {
  kStatic = 0,
  kDynamic,
  kBackground,
  kMasked,
  kSprite,
  kShapeSprite,
  kRotation,
  kMonoTrigger,
  kBlackTop,
  kScene,
  kFrameCount
};

// Where the two sprites sit in their frames, in ROM-frame coordinates. Odd,
// past column 128 or past row 32: none of it exists in a 128x32 frame.
static const uint32_t kSprX = 61, kSprY = 37, kSprW = 6, kSprH = 4;
static const uint32_t kShapeX = 200, kShapeY = 50, kShapeW = 5, kShapeH = 3;
static const uint8_t kSprite0[kSprH][kSprW] = {{1, 1, 2, 3, 3, 1},
                                               {2, 1, 2, 3, 1, 3},
                                               {3, 3, kT, 1, 2, 2},
                                               {1, 2, 1, 1, 3, kT}};
static const uint8_t kSprite1[kShapeH][kShapeW] = {
    {1, 0, 1, 1, 0}, {1, 1, 0, 1, 1}, {0, 1, 1, 1, 0}};

// A shade field with no period of 2 or 128, so reading it with the wrong
// stride or at the wrong scale cannot land on the right values by accident.
static uint8_t Shade(uint32_t f, uint32_t x, uint32_t y) {
  return (uint8_t)((x * 5u + y * 3u + ((x * y) % 7u) +
                    ((x / 8u + y / 4u) % (2u * f + 3u))) %
                   kColors);
}
// Every pixel of every plane of every frame gets its own colour.
static uint16_t C32(uint32_t f, uint32_t i) {
  return (uint16_t)(0x0800 + ((i + f * 977u) % kOPx));
}
static uint16_t C64(uint32_t f, uint32_t i) {
  return (uint16_t)(0x8000 + ((i + f * 977u) % kNPx));
}
static uint16_t Bg32(uint32_t i) { return (uint16_t)(0x2000 + i); }
static uint16_t Bg64(uint32_t i) { return (uint16_t)(0x4000 + i); }

struct Synth {
  uint32_t nframes = kFrameCount, nsprites = 2, ncompmasks = 3;
  uint16_t nbackgrounds = 1;
  bool is256x64 = true;
  uint32_t headerWidth = kOW;  // what the header claims the original plane is
  // The cROM format: 0 is header revision 20 as the editor writes it for
  // libserum 2.8 (LEGACY_SPRITES_PER_FRAME slots of 8-bit sprite IDs); from 1
  // on, header revision 21 with the format version and the slots per frame
  // (16-bit sprite IDs). SetFormat() changes both.
  uint32_t formatVersion = 0;
  uint32_t slotsPerFrame = LEGACY_SPRITES_PER_FRAME;
  std::vector<uint8_t> native;  // the ROM frames; hashed, not stored
  std::vector<uint8_t> shapemode, compmaskid, compmasks, isextraframe;
  std::vector<uint16_t> cframes, cframesx;
  std::vector<uint8_t> dynamasks, dynamasksx;
  std::vector<uint16_t> dyna4cols, dyna4colsx;
  std::vector<uint8_t> isextrasprite, spriteoriginal;
  std::vector<uint16_t> framesprites;  // SERUM_NO_SPRITE for an empty slot
  std::vector<uint16_t> spritecolored;
  std::vector<uint8_t> spritemaskx;
  std::vector<uint16_t> spritecoloredx;
  std::vector<uint8_t> activeframes;
  std::vector<uint16_t> colorrot, colorrotx;
  std::vector<uint32_t> detdwords;
  std::vector<uint16_t> detdwordpos, detareas;
  std::vector<uint32_t> triggers;
  std::vector<uint16_t> spritebb;
  std::vector<uint8_t> isextrabg;
  std::vector<uint16_t> bgframes, bgframesx, bgids;
  std::vector<uint8_t> bgmask, bgmaskx;
  std::vector<uint8_t> shdir, shdirx;
  std::vector<uint16_t> shcol, shcolx;
  std::vector<uint16_t> dynspr4cols, dynspr4colsx;
  std::vector<uint8_t> dynsprmask, dynsprmaskx;
  std::vector<uint8_t> sprshapemode;

  uint8_t* Native(uint32_t f) { return &native[(size_t)f * kNPx]; }
  const uint8_t* Native(uint32_t f) const { return &native[(size_t)f * kNPx]; }
  std::vector<uint8_t> Frame(uint32_t f) const {
    return std::vector<uint8_t>(Native(f), Native(f) + kNPx);
  }

  Synth() {
    native.assign((size_t)nframes * kNPx, 0);
    shapemode.assign(nframes, 0);
    compmaskid.assign(nframes, 255);
    compmasks.assign((size_t)ncompmasks * kNPx, 0);
    isextraframe.assign(nframes, 1);
    cframes.resize((size_t)nframes * kOPx);
    cframesx.resize((size_t)nframes * kNPx);
    dynamasks.assign((size_t)nframes * kOPx, 255);
    dynamasksx.assign((size_t)nframes * kNPx, 255);
    dyna4cols.assign((size_t)nframes * MAX_DYNA_SETS_PER_FRAME_V2 * kColors, 0);
    dyna4colsx = dyna4cols;
    isextrasprite.assign(nsprites, 1);
    framesprites.assign((size_t)nframes * slotsPerFrame, SERUM_NO_SPRITE);
    spriteoriginal.assign((size_t)nsprites * kSprPx, kT);
    spritecolored.assign((size_t)nsprites * kSprPx, 0);
    spritemaskx.assign((size_t)nsprites * kSprPx, kT);
    spritecoloredx.assign((size_t)nsprites * kSprPx, 0);
    activeframes.assign(nframes, 1);
    colorrot.assign(
        (size_t)nframes * MAX_LENGTH_COLOR_ROTATION * MAX_COLOR_ROTATION_V2, 0);
    colorrotx = colorrot;
    detdwords.assign((size_t)nsprites * MAX_SPRITE_DETECT_AREAS, 0);
    detdwordpos.assign((size_t)nsprites * MAX_SPRITE_DETECT_AREAS, 0);
    detareas.assign((size_t)nsprites * 4 * MAX_SPRITE_DETECT_AREAS, 0xffff);
    triggers.assign(nframes, 0xffffffffu);
    spritebb.assign((size_t)nframes * slotsPerFrame * 4, 0);
    isextrabg.assign(nbackgrounds, 1);
    bgframes.resize((size_t)nbackgrounds * kOPx);
    bgframesx.resize((size_t)nbackgrounds * kNPx);
    bgids.assign(nframes, 0xffff);
    bgmask.assign((size_t)nframes * kOPx, 0);
    bgmaskx.assign((size_t)nframes * kNPx, 0);
    shdir.assign((size_t)nframes * MAX_DYNA_SETS_PER_FRAME_V2, 0);
    shdirx = shdir;
    shcol.assign((size_t)nframes * MAX_DYNA_SETS_PER_FRAME_V2, 0);
    shcolx = shcol;
    dynspr4cols.assign((size_t)nsprites * MAX_DYNA_SETS_PER_SPRITE * kColors,
                       0);
    dynspr4colsx = dynspr4cols;
    dynsprmask.assign((size_t)nsprites * kSprPx, 255);
    dynsprmaskx = dynsprmask;
    sprshapemode.assign(nsprites, 0);

    for (uint32_t f = 0; f < nframes; ++f) {
      for (uint32_t i = 0; i < kOPx; ++i)
        cframes[(size_t)f * kOPx + i] = C32(f, i);
      for (uint32_t i = 0; i < kNPx; ++i)
        cframesx[(size_t)f * kNPx + i] = C64(f, i);
      for (uint32_t y = 0; y < kNH; ++y)
        for (uint32_t x = 0; x < kNW; ++x)
          Native(f)[y * kNW + x] = Shade(f, x, y);
    }
    for (uint32_t i = 0; i < kOPx; ++i) bgframes[i] = Bg32(i);
    for (uint32_t i = 0; i < kNPx; ++i) bgframesx[i] = Bg64(i);

    // kDynamic: one zone over the whole frame on both planes, set 0.
    memset(&dynamasks[(size_t)kDynamic * kOPx], 0, kOPx);
    memset(&dynamasksx[(size_t)kDynamic * kNPx], 0, kNPx);
    for (uint32_t s = 0; s < kColors; ++s) {
      dyna4cols[(size_t)kDynamic * MAX_DYNA_SETS_PER_FRAME_V2 * kColors + s] =
          (uint16_t)(0x0100 + s);
      dyna4colsx[(size_t)kDynamic * MAX_DYNA_SETS_PER_FRAME_V2 * kColors + s] =
          (uint16_t)(0x0200 + s);
    }

    // kBackground: mostly unlit, background 0 masked in everywhere.
    for (uint32_t y = 0; y < kNH; ++y)
      for (uint32_t x = 0; x < kNW; ++x)
        Native(kBackground)[y * kNW + x] = ((x + 2 * y) % 5 == 0) ? 2 : 0;
    bgids[kBackground] = 0;
    memset(&bgmask[(size_t)kBackground * kOPx], 1, kOPx);
    memset(&bgmaskx[(size_t)kBackground * kNPx], 1, kNPx);

    // kMasked: comparison mask 0 hides the lower right corner.
    compmaskid[kMasked] = 0;
    FillMask(0, 100, 40, 255, 63);

    // kSprite: a dark frame, sprite 0 somewhere inside mask 1 / its bounding
    // box, one lit pixel far outside to tell the frame apart.
    memset(Native(kSprite), 0, kNPx);
    Native(kSprite)[60 * kNW + 250] = 2;
    compmaskid[kSprite] = 1;
    FillMask(1, 32, 20, 95, 43);
    framesprites[(size_t)kSprite * slotsPerFrame] = 0;
    SetBB(kSprite, 32, 20, 95, 43);
    for (uint32_t y = 0; y < kSprH; ++y)
      for (uint32_t x = 0; x < kSprW; ++x) {
        const uint32_t i = y * MAX_SPRITE_WIDTH + x;
        spriteoriginal[i] = kSprite0[y][x];
        spritemaskx[i] = kSprite0[y][x];
        spritecoloredx[i] = (uint16_t)(0xC000 + y * 16 + x);
        // The original plane's sprite picture, as the editor stores it: at
        // that plane's own scale, half the sprite, in the top left of the
        // array. The runtime never reads it.
        if (x < kSprW / 2 && y < kSprH / 2)
          spritecolored[i] = (uint16_t)(0xD000 + y * 16 + x);
      }
    detareas[0] = 0, detareas[1] = 0, detareas[2] = kSprW, detareas[3] = kSprH;
    detdwords[0] = 1u | (2u << 8) | (3u << 16) | (1u << 24);  // row 1, x 1..4
    detdwordpos[0] = 1 * MAX_SPRITE_WIDTH + 1;
    dynsprmask[0] = 0;   // original plane: sprite pixel (0,0) is dynamic
    dynsprmaskx[1] = 0;  // extra plane: sprite pixel (1,0) is dynamic
    for (uint32_t s = 0; s < kColors; ++s) {
      dynspr4cols[s] = (uint16_t)(0xE000 + s);
      dynspr4colsx[s] = (uint16_t)(0xE100 + s);
    }
    PlaceSprite0(Native(kSprite), kSprX, kSprY);

    // kShapeSprite: sprite 1 is matched by shape, in the lower right.
    memset(Native(kShapeSprite), 0, kNPx);
    Native(kShapeSprite)[61 * kNW + 3] = 1;
    compmaskid[kShapeSprite] = 2;
    FillMask(2, 180, 44, 239, 60);
    framesprites[(size_t)kShapeSprite * slotsPerFrame] = 1;
    SetBB(kShapeSprite, 180, 44, 239, 60);
    sprshapemode[1] = 1;
    for (uint32_t y = 0; y < kShapeH; ++y)
      for (uint32_t x = 0; x < kShapeW; ++x) {
        const uint32_t i = kSprPx + y * MAX_SPRITE_WIDTH + x;
        spriteoriginal[i] = kSprite1[y][x] ? 3 : 0;
        spritemaskx[i] = spriteoriginal[i];
        spritecoloredx[i] = (uint16_t)(0xC800 + y * 16 + x);
        if (x < kShapeW / 2 && y < kShapeH / 2)
          spritecolored[i] = (uint16_t)(0xD800 + y * 16 + x);
      }
    detareas[4 * MAX_SPRITE_DETECT_AREAS + 0] = 0;
    detareas[4 * MAX_SPRITE_DETECT_AREAS + 1] = 0;
    detareas[4 * MAX_SPRITE_DETECT_AREAS + 2] = kShapeW;
    detareas[4 * MAX_SPRITE_DETECT_AREAS + 3] = kShapeH;
    detdwords[MAX_SPRITE_DETECT_AREAS] = 3u | (3u << 8) | (3u << 24);
    detdwordpos[MAX_SPRITE_DETECT_AREAS] = 1 * MAX_SPRITE_WIDTH + 0;
    for (uint32_t y = 0; y < kShapeH; ++y)
      for (uint32_t x = 0; x < kShapeW; ++x)
        Native(kShapeSprite)[(kShapeY + y) * kNW + kShapeX + x] =
            kSprite1[y][x] ? (uint8_t)(1 + (x + y) % 3) : 0;

    // kRotation: one colour per plane, each in a two-colour rotation.
    for (uint32_t i = 0; i < kOPx; ++i)
      cframes[(size_t)kRotation * kOPx + i] = 0xF000;
    for (uint32_t i = 0; i < kNPx; ++i)
      cframesx[(size_t)kRotation * kNPx + i] = 0xF100;
    uint16_t* rot = &colorrot[(size_t)kRotation * MAX_LENGTH_COLOR_ROTATION *
                              MAX_COLOR_ROTATION_V2];
    rot[0] = 2, rot[1] = 100, rot[2] = 0xF000, rot[3] = 0xF001;
    rot = &colorrotx[(size_t)kRotation * MAX_LENGTH_COLOR_ROTATION *
                     MAX_COLOR_ROTATION_V2];
    rot[0] = 2, rot[1] = 100, rot[2] = 0xF100, rot[3] = 0xF101;

    triggers[kMonoTrigger] = MONOCHROME_TRIGGER_ID;

    // kBlackTop: nothing in the first 4096 bytes, which is all a 128x32
    // reading of the frame would look at.
    memset(Native(kBlackTop), 0, kNPx);
    for (uint32_t y = 40; y < 50; ++y)
      for (uint32_t x = 10; x < 20; ++x) Native(kBlackTop)[y * kNW + x] = 3;
  }

  void FillMask(uint32_t mask, uint32_t x0, uint32_t y0, uint32_t x1,
                uint32_t y1) {
    for (uint32_t y = y0; y <= y1; ++y)
      for (uint32_t x = x0; x <= x1; ++x)
        compmasks[(size_t)mask * kNPx + y * kNW + x] = 1;
  }
  void SetBB(uint32_t f, uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1,
             uint32_t slot = 0) {
    uint16_t* bb = &spritebb[((size_t)f * slotsPerFrame + slot) * 4];
    bb[0] = x0, bb[1] = y0, bb[2] = x1, bb[3] = y1;
  }
  // Sprite `from` again as sprites nsprites..to: more sprites, `to` the last.
  void CopySprite(uint32_t from, uint32_t to) {
    const uint32_t count = to + 1;
    const auto grow = [&](auto& v) {
      const size_t per = v.size() / nsprites;
      const size_t start = (size_t)from * per;
      for (uint32_t id = nsprites; id < count; ++id)
        v.insert(v.end(), v.begin() + start, v.begin() + start + per);
    };
    grow(isextrasprite);
    grow(spriteoriginal);
    grow(spritecolored);
    grow(spritemaskx);
    grow(spritecoloredx);
    grow(detdwords);
    grow(detdwordpos);
    grow(detareas);
    grow(dynspr4cols);
    grow(dynspr4colsx);
    grow(dynsprmask);
    grow(dynsprmaskx);
    grow(sprshapemode);
    nsprites = count;
  }
  // Another format and slot count, the slots a frame has kept.
  void SetFormat(uint32_t version, uint32_t slots) {
    std::vector<uint16_t> sprites((size_t)nframes * slots, SERUM_NO_SPRITE);
    std::vector<uint16_t> boxes((size_t)nframes * slots * 4, 0);
    const uint32_t kept = std::min(slots, slotsPerFrame);
    for (uint32_t f = 0; f < nframes; ++f)
      for (uint32_t i = 0; i < kept; ++i) {
        sprites[(size_t)f * slots + i] =
            framesprites[(size_t)f * slotsPerFrame + i];
        for (uint32_t k = 0; k < 4; ++k)
          boxes[((size_t)f * slots + i) * 4 + k] =
              spritebb[((size_t)f * slotsPerFrame + i) * 4 + k];
      }
    framesprites.swap(sprites);
    spritebb.swap(boxes);
    formatVersion = version;
    slotsPerFrame = slots;
  }
  static void PlaceSprite0(uint8_t* frame, uint32_t x0, uint32_t y0) {
    for (uint32_t y = 0; y < kSprH; ++y)
      for (uint32_t x = 0; x < kSprW; ++x)
        // A transparent sprite pixel matches anything; make it something.
        frame[(y0 + y) * kNW + x0 + x] =
            kSprite0[y][x] == kT ? 3 : kSprite0[y][x];
  }

  template <typename T>
  static void Put(std::vector<uint8_t>& out, const std::vector<T>& v) {
    const uint8_t* p = (const uint8_t*)v.data();
    out.insert(out.end(), p, p + v.size() * sizeof(T));
  }
  template <typename T>
  static void PutValue(std::vector<uint8_t>& out, T v) {
    const uint8_t* p = (const uint8_t*)&v;
    out.insert(out.end(), p, p + sizeof(T));
  }

  // The cROM exactly as the editor writes it: header revision 20 for format
  // version 0, revision 21 from format version 1 on.
  std::vector<uint8_t> Serialize() const {
    std::vector<uint32_t> hashes(nframes);
    const uint32_t hashPx = is256x64 ? kNPx : kOPx;
    for (uint32_t f = 0; f < nframes; ++f) {
      uint8_t* fr = const_cast<uint8_t*>(Native(f));
      uint8_t* mask =
          compmaskid[f] < 255
              ? const_cast<uint8_t*>(&compmasks[(size_t)compmaskid[f] * hashPx])
              : NULL;
      hashes[f] =
          mask ? crc32_fast_mask(fr, mask, hashPx) : crc32_fast(fr, hashPx);
    }
    std::vector<uint8_t> out;
    char name[64] = {0};
    snprintf(name, sizeof(name), "%s", kRom);
    out.insert(out.end(), name, name + 64);
    PutValue<uint32_t>(out, (formatVersion >= 1 ? 21 : 20) * sizeof(uint32_t));
    PutValue<uint32_t>(out, headerWidth);
    PutValue<uint32_t>(out, kOH);
    PutValue<uint32_t>(out, kNW);
    PutValue<uint32_t>(out, kNH);
    PutValue<uint32_t>(out, nframes);
    PutValue<uint32_t>(out, kColors);
    PutValue<uint32_t>(out, ncompmasks);
    PutValue<uint32_t>(out, nsprites);
    PutValue<uint16_t>(out, nbackgrounds);
    PutValue<int32_t>(out, is256x64 ? 1 : 0);
    if (formatVersion >= 1) {
      PutValue<uint32_t>(out, formatVersion);
      PutValue<uint32_t>(out, slotsPerFrame);
    }
    Put(out, hashes);
    Put(out, shapemode);
    Put(out, compmaskid);
    Put(out, compmasks);
    Put(out, isextraframe);
    Put(out, cframes);
    Put(out, cframesx);
    Put(out, dynamasks);
    Put(out, dynamasksx);
    Put(out, dyna4cols);
    Put(out, dyna4colsx);
    Put(out, isextrasprite);
    if (formatVersion >= 1) {
      Put(out, framesprites);
    } else {
      std::vector<uint8_t> narrow(framesprites.size());
      for (size_t i = 0; i < narrow.size(); ++i)
        narrow[i] = framesprites[i] == SERUM_NO_SPRITE
                        ? 255
                        : static_cast<uint8_t>(framesprites[i]);
      Put(out, narrow);
    }
    Put(out, spriteoriginal);
    Put(out, spritecolored);
    Put(out, spritemaskx);
    Put(out, spritecoloredx);
    Put(out, activeframes);
    Put(out, colorrot);
    Put(out, colorrotx);
    Put(out, detdwords);
    Put(out, detdwordpos);
    Put(out, detareas);
    Put(out, triggers);
    Put(out, spritebb);
    Put(out, isextrabg);
    Put(out, bgframes);
    Put(out, bgframesx);
    Put(out, bgids);
    Put(out, bgmask);
    Put(out, bgmaskx);
    Put(out, shdir);
    Put(out, shcol);
    Put(out, shdirx);
    Put(out, shcolx);
    Put(out, dynspr4cols);
    Put(out, dynspr4colsx);
    Put(out, dynsprmask);
    Put(out, dynsprmaskx);
    Put(out, sprshapemode);
    return out;
  }
};

static std::filesystem::path Dir(void) {
  return std::filesystem::temp_directory_path() / "libserum_tests" / "n256";
}

static Serum_Frame_Struc* LoadUnchecked(const Synth& s, uint8_t flags,
                                        bool viaConcentrate, const char* csv) {
  const std::filesystem::path dir = Dir();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / kRom);
  const std::filesystem::path csvPath =
      dir / kRom / (std::string(kRom) + ".pup.csv");
  if (csv) {
    std::ofstream out(csvPath);
    out << csv;
  }
  Serum_SetMaximumUnknownFramesToSkip(0);
  Serum_SetIgnoreUnknownFramesTimeout(0);
  if (!viaConcentrate)
    return source::LoadCrom(s.Serialize(), flags,
                            csv ? csvPath.string().c_str() : NULL);
  const bool written = source::WriteCromc(
      s.Serialize(), dir, kRom, csv ? csvPath.string().c_str() : NULL);
  // The scenes are in the cROMc; Serum_Load() reads no pup.csv beside it.
  std::filesystem::remove(csvPath);
  if (!written) {
    Serum_Dispose();
    return NULL;
  }
  return Serum_Load(dir.string().c_str(), kRom, flags);
}

// Load the project through the public calls. Without `viaConcentrate` the
// source is loaded as an authoring tool loads it; with it, the cROMc written
// from the source is loaded through Serum_Load(), the path a player takes.
static bool Load(const Synth& s, uint8_t flags, bool viaConcentrate,
                 const char* csv = NULL) {
  const std::filesystem::path dir = Dir();
  Serum_Frame_Struc* loaded = LoadUnchecked(s, flags, viaConcentrate, csv);
  CHECK(loaded != NULL);
  CHECK_EQ(std::filesystem::exists(dir / kRom / (std::string(kRom) + ".cROMc")),
           viaConcentrate);
  return loaded != NULL;
}

// Load the cROMc a previous Load(..., true) left behind again, with exactly
// these flags.
static bool Reload(uint8_t flags) {
  Serum_Dispose();
  Serum_SetMaximumUnknownFramesToSkip(0);
  Serum_SetIgnoreUnknownFramesTimeout(0);
  const std::filesystem::path dir = Dir();
  Serum_Frame_Struc* loaded = Serum_Load(dir.string().c_str(), kRom, flags);
  CHECK(loaded != NULL);
  lastTriggerID = 0xffffffff;
  return loaded != NULL;
}

static void Unload(void) {
  Serum_Dispose();
  Serum_SetMaximumUnknownFramesToSkip(0);
  std::error_code ec;
  std::filesystem::remove_all(Dir(), ec);
}

// The caller's buffer is exactly one ROM frame, on the heap, so a read past
// it is something the sanitizer build reports.
static uint32_t Colorize(const std::vector<uint8_t>& native) {
  std::vector<uint8_t> frame(native.begin(), native.begin() + kNPx);
  frame.shrink_to_fit();
  return Serum_Colorize(frame.data());
}

template <typename Expected>
static void ExpectPlaneAt(const char* file, int line, const uint16_t* plane,
                          uint32_t w, uint32_t h, Expected expected) {
  ++g_checks;
  if (!plane) {
    Fail(file, line, "plane is missing");
    return;
  }
  uint32_t bad = 0, bx = 0, by = 0;
  uint16_t got = 0, want = 0;
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) {
      const uint16_t e = expected(x, y);
      if (plane[y * w + x] == e) continue;
      if (!bad++) bx = x, by = y, got = plane[y * w + x], want = e;
    }
  if (bad)
    Fail(file, line,
         "%u of %u pixels differ; first at (%u,%u): got 0x%04x, want 0x%04x",
         bad, w * h, bx, by, got, want);
}
// Variadic because a lambda's capture list has commas in it.
#define EXPECT_PLANE32(...)                                           \
  n256::ExpectPlaneAt(__FILE__, __LINE__, mySerum.frame32, n256::kOW, \
                      n256::kOH, __VA_ARGS__)
#define EXPECT_PLANE64(...)                                           \
  n256::ExpectPlaneAt(__FILE__, __LINE__, mySerum.frame64, n256::kNW, \
                      n256::kNH, __VA_ARGS__)

static const uint8_t kBothPlanes =
    FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES;

// The call produced the 256x64 plane and nothing else.
#define EXPECT_ONLY_PLANE64()                             \
  do {                                                    \
    CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);    \
    CHECK(!(mySerum.flags & FLAG_RETURNED_32P_FRAME_OK)); \
    CHECK_EQ(mySerum.width64, 256);                       \
    CHECK_EQ(mySerum.width32, 0);                         \
  } while (0)
// The call produced no plane at all.
#define EXPECT_NO_PLANE()                                                \
  do {                                                                   \
    CHECK(!(mySerum.flags &                                              \
            (FLAG_RETURNED_32P_FRAME_OK | FLAG_RETURNED_64P_FRAME_OK))); \
    CHECK_EQ(mySerum.width64, 0);                                        \
    CHECK_EQ(mySerum.width32, 0);                                        \
  } while (0)

}  // namespace n256

// The flag survives both load paths and leaves one plane: 256x64. There is no
// 128x32 plane, not even an allocated one. It must not outlive the
// colorization it came with.
static void Test_N256LoadsAndForgets(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    CHECK(g_serumData.is256x64);
    CHECK_EQ(NativeFrameWidth(), 256);
    CHECK_EQ(NativeFrameHeight(), 64);
    CHECK(ExtraPlaneIsNative());
    CHECK_EQ(g_serumData.fwidth, 128);
    CHECK_EQ(g_serumData.fheight, 32);
    CHECK_EQ(mySerum.width32, 0);
    CHECK_EQ(mySerum.width64, 256);
    CHECK(mySerum.frame32 == NULL);
    CHECK(mySerum.rotations32 == NULL);
    CHECK(mySerum.rotationsinframe32 == NULL);
    CHECK(mySerum.frame64 != NULL);
    CHECK(mySerum.flags & FLAG_RETURNED_EXTRA_AVAILABLE);
    // Nothing is scaled for these projects, in either direction.
    CHECK(!upscaleExtraFromOriginal);
    CHECK(!isoriginalrequested);
    CHECK(!isoriginalfallbackrequested);
    n256::Unload();
    CHECK(!g_serumData.is256x64);
  }
}

// The flag means one geometry only. Anything else is refused at load rather
// than rendered with buffers sized for something the file is not.
static void Test_N256RejectsOtherGeometry(void) {
  n256::Synth s;
  s.headerWidth = 192;
  CHECK(n256::LoadUnchecked(s, n256::kBothPlanes, false, NULL) == NULL);
  n256::Unload();
}

// Identification hashes the whole 256x64 frame: a difference in the last rows
// is a different frame, and a comparison mask is 256x64 too.
static void Test_N256Identification(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    for (uint32_t f = 0; f < n256::kScene; ++f) {
      // Its trigger starts a monochrome stream, which would then show the
      // unknown frames below; it has a test of its own.
      if (f == n256::kMonoTrigger) continue;
      const uint32_t r = n256::Colorize(s.Frame(f));
      CHECK(r != IDENTIFY_NO_FRAME && r != IDENTIFY_SAME_FRAME);
      CHECK_EQ(mySerum.frameID, f);
    }
    // No mask: one pixel in row 50 makes it a frame nobody knows.
    std::vector<uint8_t> frame = s.Frame(n256::kStatic);
    frame[50 * n256::kNW + 200] ^= 1;
    CHECK_EQ(n256::Colorize(frame), IDENTIFY_NO_FRAME);
    // Masked: the same change under the mask is still the frame...
    frame = s.Frame(n256::kMasked);
    frame[50 * n256::kNW + 200] ^= 1;
    frame[63 * n256::kNW + 255] ^= 1;
    CHECK(n256::Colorize(frame) != IDENTIFY_NO_FRAME);
    CHECK_EQ(mySerum.frameID, n256::kMasked);
    // ...and outside it, in the same rows, it is not.
    frame = s.Frame(n256::kMasked);
    frame[60 * n256::kNW + 5] ^= 1;
    CHECK_EQ(n256::Colorize(frame), IDENTIFY_NO_FRAME);
    n256::Unload();
  }
}

// Static content: the 256x64 plane shows the frame authored for it, and that
// is the only plane.
static void Test_N256StaticContent(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, FLAG_REQUEST_64P_FRAMES, viaConcentrate != 0)) continue;
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(mySerum.frameID, n256::kStatic);
    EXPECT_ONLY_PLANE64();
    EXPECT_PLANE64([](uint32_t x, uint32_t y) {
      return n256::C64(n256::kStatic, y * n256::kNW + x);
    });
    n256::Unload();
  }
}

// Dynamic content: the plane takes the ROM shade of its own pixel and the
// extra plane's colour set. Nothing is scaled.
static void Test_N256DynamicContent(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, FLAG_REQUEST_64P_FRAMES, viaConcentrate != 0)) continue;
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK_EQ(mySerum.frameID, n256::kDynamic);
    EXPECT_ONLY_PLANE64();
    EXPECT_PLANE64([](uint32_t x, uint32_t y) {
      return (uint16_t)(0x0200 + n256::Shade(n256::kDynamic, x, y));
    });
    // The copy kept for re-rendering the frame later is the whole frame.
    CHECK(memcmp(lastFrame, s.Native(n256::kDynamic), n256::kNPx) == 0);
    n256::Unload();
  }
}

// The background shows where its mask is set and the ROM lit nothing, judged
// on the plane's own ROM pixel.
static void Test_N256BackgroundOverBlack(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, FLAG_REQUEST_64P_FRAMES, viaConcentrate != 0)) continue;
    n256::Colorize(s.Frame(n256::kBackground));
    CHECK_EQ(mySerum.frameID, n256::kBackground);
    const uint8_t* rom = s.Native(n256::kBackground);
    EXPECT_ONLY_PLANE64();
    EXPECT_PLANE64([rom](uint32_t x, uint32_t y) {
      const uint32_t i = y * n256::kNW + x;
      return rom[i] == 0 ? n256::Bg64(i) : n256::C64(n256::kBackground, i);
    });
    n256::Unload();
  }
}

// What the plane must show for sprite 0 found at ROM position (sx, sy).
static uint16_t N256SpritePlane64(uint32_t sx, uint32_t sy, uint32_t x,
                                  uint32_t y) {
  const uint16_t under = n256::C64(n256::kSprite, y * n256::kNW + x);
  if (x < sx || y < sy || x >= sx + n256::kSprW || y >= sy + n256::kSprH)
    return under;
  const uint32_t px = x - sx, py = y - sy;
  if (n256::kSprite0[py][px] == n256::kT) return under;
  // Sprite pixel (1,0) is dynamic on this plane: its own ROM shade picks.
  if (px == 1 && py == 0) return (uint16_t)(0xE100 + n256::kSprite0[0][1]);
  return (uint16_t)(0xC000 + py * 16 + px);
}

// Sprites are looked for in the ROM frame as it is: the bounding box, the
// detection area and the position found are all 256x64 coordinates. This one
// sits at an odd position in row 37, which a 128x32 frame does not have.
static void Test_N256SpriteDetection(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    uint16_t which[MAX_SPRITES_PER_FRAME];
    uint8_t count = 0;
    uint16_t frx[MAX_SPRITES_PER_FRAME], fry[MAX_SPRITES_PER_FRAME],
        spx[MAX_SPRITES_PER_FRAME], spy[MAX_SPRITES_PER_FRAME],
        wid[MAX_SPRITES_PER_FRAME], hei[MAX_SPRITES_PER_FRAME];
    std::vector<uint8_t> frame = s.Frame(n256::kSprite);
    CHECK(Check_Spritesv2(frame.data(), n256::kSprite, which, &count, frx, fry,
                          spx, spy, wid, hei));
    CHECK_EQ(count, 1);
    if (count == 1) {
      CHECK_EQ(which[0], 0);
      CHECK_EQ(frx[0], n256::kSprX);
      CHECK_EQ(fry[0], n256::kSprY);
      CHECK_EQ(spx[0], 0);
      CHECK_EQ(spy[0], 0);
      CHECK_EQ(wid[0], n256::kSprW);
      CHECK_EQ(hei[0], n256::kSprH);
    }
    // Moved somewhere else inside the bounding box, it is found there.
    memset(frame.data(), 0, n256::kNPx);
    frame[60 * n256::kNW + 250] = 2;
    n256::Synth::PlaceSprite0(frame.data(), 88, 21);
    count = 0;
    CHECK(Check_Spritesv2(frame.data(), n256::kSprite, which, &count, frx, fry,
                          spx, spy, wid, hei));
    CHECK_EQ(count, 1);
    if (count == 1) {
      CHECK_EQ(frx[0], 88);
      CHECK_EQ(fry[0], 21);
    }
    // Sticking out of the bounding box, it is not a match.
    memset(frame.data(), 0, n256::kNPx);
    n256::Synth::PlaceSprite0(frame.data(), 93, 21);
    count = 0;
    CHECK(!Check_Spritesv2(frame.data(), n256::kSprite, which, &count, frx, fry,
                           spx, spy, wid, hei));
    CHECK_EQ(count, 0);

    // Shape mode goes through its own copy of the frame, which is a whole
    // ROM frame as well.
    frame = s.Frame(n256::kShapeSprite);
    count = 0;
    CHECK(Check_Spritesv2(frame.data(), n256::kShapeSprite, which, &count, frx,
                          fry, spx, spy, wid, hei));
    CHECK_EQ(count, 1);
    if (count == 1) {
      CHECK_EQ(which[0], 1);
      CHECK_EQ(frx[0], n256::kShapeX);
      CHECK_EQ(fry[0], n256::kShapeY);
      CHECK_EQ(wid[0], n256::kShapeW);
      CHECK_EQ(hei[0], n256::kShapeH);
    }
    n256::Unload();
  }
}

// The same sprite in two slots, each with its own bounding box, is found in
// both (issue #49 of the editor).
static void Test_SameSpriteInTwoSlots(void) {
  n256::Synth s;
  s.SetBB(n256::kSprite, 32, 20, 70, 43, 0);
  s.framesprites[(size_t)n256::kSprite * s.slotsPerFrame + 1] = 0;
  s.SetBB(n256::kSprite, 80, 20, 127, 43, 1);
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    uint16_t which[MAX_SPRITES_PER_FRAME];
    uint8_t count = 0;
    uint16_t frx[MAX_SPRITES_PER_FRAME], fry[MAX_SPRITES_PER_FRAME],
        spx[MAX_SPRITES_PER_FRAME], spy[MAX_SPRITES_PER_FRAME],
        wid[MAX_SPRITES_PER_FRAME], hei[MAX_SPRITES_PER_FRAME];
    std::vector<uint8_t> frame = s.Frame(n256::kSprite);
    n256::Synth::PlaceSprite0(frame.data(), 100, 25);
    CHECK(Check_Spritesv2(frame.data(), n256::kSprite, which, &count, frx, fry,
                          spx, spy, wid, hei));
    CHECK_EQ(count, 2);
    if (count == 2) {
      CHECK_EQ(which[0], 0);
      CHECK_EQ(frx[0], n256::kSprX);
      CHECK_EQ(fry[0], n256::kSprY);
      CHECK_EQ(which[1], 0);
      CHECK_EQ(frx[1], 100);
      CHECK_EQ(fry[1], 25);
    }
    n256::Unload();
  }
}

// A sprite found at ROM position (x, y) is drawn there, 1:1, from the
// extra-plane sprite arrays. The half-size picture the file also stores for
// the 128x32 plane goes nowhere.
static void Test_N256SpriteDrawing(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, FLAG_REQUEST_64P_FRAMES, viaConcentrate != 0)) continue;
    const uint32_t positions[2][2] = {{n256::kSprX, n256::kSprY}, {88, 21}};
    for (const auto& pos : positions) {
      std::vector<uint8_t> frame(n256::kNPx, 0);
      frame[60 * n256::kNW + 250] = 2;
      n256::Synth::PlaceSprite0(frame.data(), pos[0], pos[1]);
      const uint32_t r = n256::Colorize(frame);
      CHECK(r != IDENTIFY_NO_FRAME && r != IDENTIFY_SAME_FRAME);
      CHECK_EQ(mySerum.frameID, n256::kSprite);
      const uint32_t sx = pos[0], sy = pos[1];
      EXPECT_ONLY_PLANE64();
      EXPECT_PLANE64([sx, sy](uint32_t x, uint32_t y) {
        return N256SpritePlane64(sx, sy, x, y);
      });
    }
    n256::Unload();
  }
}

// The plane rotates with the extra plane's table, all of it, and nothing is
// reported for a 32p plane.
static void Test_N256Rotation(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    const uint32_t timer = n256::Colorize(s.Frame(n256::kRotation));
    CHECK(timer > 0 && timer <= 100);
    EXPECT_ONLY_PLANE64();
    EXPECT_PLANE64([](uint32_t, uint32_t) { return (uint16_t)0xF100; });
    // Long overdue.
    colorshiftinittime32[0] = GetMonotonicTimeMs() - 1000;
    colorshiftinittime64[0] = GetMonotonicTimeMs() - 1000;
    const uint32_t rotated = Serum_Rotate();
    CHECK(!(rotated & FLAG_RETURNED_V2_ROTATED32));
    CHECK(rotated & FLAG_RETURNED_V2_ROTATED64);
    EXPECT_PLANE64([](uint32_t, uint32_t) { return (uint16_t)0xF101; });
    n256::Unload();
  }
}

// 32p and 64p requested together: the 256x64 plane, and no 32p plane beside
// it -- no buffer, no flag, no width. A trigger on the frame is reported.
static void Test_N256RequestBoth(void) {
  n256::Synth s;
  s.triggers[n256::kStatic] = 1234;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    CHECK(mySerum.frame32 == NULL);
    CHECK_EQ(mySerum.width32, 0);
    CHECK_EQ(mySerum.width64, 256);
    const uint32_t r = n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(r, 0);
    CHECK_EQ(mySerum.frameID, n256::kStatic);
    CHECK_EQ(mySerum.triggerID, 1234);
    EXPECT_ONLY_PLANE64();
    EXPECT_PLANE64([](uint32_t x, uint32_t y) {
      return n256::C64(n256::kStatic, y * n256::kNW + x);
    });
    n256::Unload();
  }
}

// 32p alone asks for a plane these projects do not have. The colorization
// still loads, frames are still identified and their triggers still reported;
// there is just no picture, known frame or not.
static void Test_N256Request32pOnly(void) {
  n256::Synth s;
  s.triggers[n256::kStatic] = 1234;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    for (int direct = 0; direct <= viaConcentrate; ++direct) {
      if (!n256::Load(s, FLAG_REQUEST_32P_FRAMES, viaConcentrate != 0))
        continue;
      if (direct && !n256::Reload(FLAG_REQUEST_32P_FRAMES)) continue;
      CHECK(g_serumData.is256x64);
      CHECK(mySerum.frame32 == NULL);
      CHECK(mySerum.frame64 == NULL);
      CHECK_EQ(mySerum.width32, 0);
      CHECK_EQ(mySerum.width64, 0);
      CHECK(!isextrarequested);

      uint32_t r = n256::Colorize(s.Frame(n256::kStatic));
      CHECK_EQ(r, 0);
      CHECK_EQ(mySerum.frameID, n256::kStatic);
      CHECK_EQ(mySerum.triggerID, 1234);
      EXPECT_NO_PLANE();

      // Further frames go through identification, sprite detection and the
      // render calls with no plane to write to. With no trigger and no
      // picture they have nothing new to tell the caller, which is what
      // "already on the display" reports.
      r = n256::Colorize(s.Frame(n256::kSprite));
      CHECK_EQ(r, IDENTIFY_SAME_FRAME);
      CHECK_EQ(lastfound, n256::kSprite);
      EXPECT_NO_PLANE();
      r = n256::Colorize(s.Frame(n256::kRotation));
      CHECK_EQ(r, IDENTIFY_SAME_FRAME);
      CHECK_EQ(lastfound, n256::kRotation);
      EXPECT_NO_PLANE();
      CHECK_EQ(Serum_Rotate() &
                   (FLAG_RETURNED_V2_ROTATED32 | FLAG_RETURNED_V2_ROTATED64),
               0);

      // An unknown frame is "shown" in grey on no plane either.
      Serum_SetMaximumUnknownFramesToSkip(1);
      std::vector<uint8_t> frame(n256::kNPx);
      for (uint32_t i = 0; i < n256::kNPx; ++i)
        frame[i] = n256::Shade(77, i % n256::kNW, i / n256::kNW);
      CHECK_EQ(n256::Colorize(frame), 0);
      CHECK_EQ(mySerum.frameID, 0xfffffffd);
      EXPECT_NO_PLANE();
      n256::Unload();
    }
  }
}

// FLAG_REQUEST_FALLBACK: "the other plane will do". With a 32p-only request
// that is the 256x64 plane, for every frame. With a 64p request there is
// nothing to fall back to and the flag changes nothing.
static void Test_N256RequestFallback(void) {
  const n256::Synth s;
  // FLAG_REQUEST_FORCE keeps a load from the source from widening the
  // request, so there the block loader has to keep the extra-plane data on its
  // own.
  const uint8_t requests[4] = {
      FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_FALLBACK,
      FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_FALLBACK | FLAG_REQUEST_FORCE,
      FLAG_REQUEST_64P_FRAMES | FLAG_REQUEST_FALLBACK,
      n256::kBothPlanes | FLAG_REQUEST_FALLBACK,
  };
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    for (uint8_t request : requests) {
      // `direct` loads the generated cROMc on its own, where the extra-plane
      // data is kept or dropped by these flags alone.
      for (int direct = 0; direct <= viaConcentrate; ++direct) {
        if (!n256::Load(s, request, viaConcentrate != 0)) continue;
        if (direct && !n256::Reload(request)) continue;
        CHECK(mySerum.frame32 == NULL);
        CHECK(mySerum.frame64 != NULL);
        CHECK_EQ(mySerum.width32, 0);
        CHECK_EQ(mySerum.width64, 256);
        CHECK(!isoriginalfallbackrequested);

        n256::Colorize(s.Frame(n256::kDynamic));
        CHECK_EQ(mySerum.frameID, n256::kDynamic);
        EXPECT_ONLY_PLANE64();
        EXPECT_PLANE64([](uint32_t x, uint32_t y) {
          return (uint16_t)(0x0200 + n256::Shade(n256::kDynamic, x, y));
        });

        n256::Colorize(s.Frame(n256::kSprite));
        CHECK_EQ(mySerum.frameID, n256::kSprite);
        EXPECT_ONLY_PLANE64();
        EXPECT_PLANE64([](uint32_t x, uint32_t y) {
          return N256SpritePlane64(n256::kSprX, n256::kSprY, x, y);
        });
        n256::Unload();
      }
    }
  }
}

// A frame nobody knows is shown in grey on the 256x64 plane, pixel for pixel,
// and on that plane only -- whichever request produced the plane.
static void Test_N256UnknownFrameFallback(void) {
  const n256::Synth s;
  const uint8_t requests[3] = {n256::kBothPlanes, FLAG_REQUEST_64P_FRAMES,
                               FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_FALLBACK};
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    for (uint8_t request : requests) {
      if (!n256::Load(s, request, viaConcentrate != 0)) continue;
      Serum_SetMaximumUnknownFramesToSkip(1);
      std::vector<uint8_t> frame(n256::kNPx);
      for (uint32_t y = 0; y < n256::kNH; ++y)
        for (uint32_t x = 0; x < n256::kNW; ++x)
          frame[y * n256::kNW + x] = n256::Shade(77, x, y);
      CHECK_EQ(n256::Colorize(frame), 0);
      CHECK_EQ(mySerum.frameID, 0xfffffffd);
      EXPECT_ONLY_PLANE64();
      EXPECT_PLANE64([](uint32_t x, uint32_t y) {
        return grayscale_4[n256::Shade(77, x, y)];
      });
      n256::Unload();
    }
  }
}

// The monochrome palette trigger takes its palette from the frame's
// extra-plane colour set, the only one these projects are rendered from.
static void Test_N256MonochromePalette(void) {
  n256::Synth s;
  s.triggers[n256::kDynamic] = MONOCHROME_PALETTE_TRIGGER_ID;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, FLAG_REQUEST_64P_FRAMES, viaConcentrate != 0)) continue;
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK_EQ(mySerum.frameID, n256::kDynamic);
    CHECK(monochromePaletteMode);
    std::vector<uint8_t> frame(n256::kNPx);
    for (uint32_t i = 0; i < n256::kNPx; ++i)
      frame[i] = n256::Shade(77, i % n256::kNW, i / n256::kNW);
    CHECK_EQ(n256::Colorize(frame), 0);
    CHECK_EQ(mySerum.frameID, 0xfffffffd);
    EXPECT_ONLY_PLANE64();
    EXPECT_PLANE64([](uint32_t x, uint32_t y) {
      return (uint16_t)(0x0200 + n256::Shade(77, x, y));
    });
    n256::Unload();
  }
  // Without extra content the frame has no such set, and the 128x32 plane's
  // is not taken in its place.
  s.isextraframe[n256::kDynamic] = 0;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, FLAG_REQUEST_64P_FRAMES, viaConcentrate != 0)) continue;
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK_EQ(mySerum.frameID, n256::kDynamic);
    CHECK(!monochromePaletteMode);
    CHECK_EQ(monochromePaletteV2Length, 0);
    n256::Unload();
  }
}

// A frame, a background or a sprite without extra-plane data leaves its frame
// with nothing to render: the frame is identified, its trigger is reported,
// and no plane is produced. What the file stores for the 128x32 plane is not
// scaled up in its place, with or without FLAG_REQUEST_FALLBACK, and the
// plane keeps the picture it had.
static void Test_N256WithoutExtraData(void) {
  const uint8_t requests[3] = {FLAG_REQUEST_64P_FRAMES,
                               n256::kBothPlanes | FLAG_REQUEST_FALLBACK,
                               FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_FALLBACK};
  // Which piece is missing, and the frame that then has no plane.
  const uint32_t victims[3] = {n256::kStatic, n256::kBackground, n256::kSprite};
  for (int missing = 0; missing < 3; ++missing) {
    n256::Synth s;
    if (missing == 0) s.isextraframe[n256::kStatic] = 0;
    if (missing == 1) s.isextrabg[0] = 0;
    if (missing == 2) s.isextrasprite[0] = 0;
    const uint32_t victim = victims[missing];
    s.triggers[victim] = 1234;
    for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
      for (uint8_t request : requests) {
        if (!n256::Load(s, request, viaConcentrate != 0)) continue;
        // A complete frame first, so the plane holds a known picture.
        n256::Colorize(s.Frame(n256::kDynamic));
        EXPECT_ONLY_PLANE64();

        const uint32_t r = n256::Colorize(s.Frame(victim));
        CHECK_EQ(r, 0);
        CHECK_EQ(mySerum.frameID, victim);
        CHECK_EQ(mySerum.triggerID, 1234);
        EXPECT_NO_PLANE();
        CHECK(mySerum.frame32 == NULL);
        EXPECT_PLANE64([](uint32_t x, uint32_t y) {
          return (uint16_t)(0x0200 + n256::Shade(n256::kDynamic, x, y));
        });

        // The next complete frame is rendered as usual.
        n256::Colorize(s.Frame(n256::kRotation));
        CHECK_EQ(mySerum.frameID, n256::kRotation);
        EXPECT_ONLY_PLANE64();
        EXPECT_PLANE64([](uint32_t, uint32_t) { return (uint16_t)0xF100; });
        n256::Unload();
      }
    }
  }
}

// A black frame does not end a monochrome stream -- but only a frame that is
// black all the way down. This one is black in its first 4096 bytes and lit
// below, so it does end it, and the unknown frame after it is not shown.
static void Test_N256BlackFrameIsJudgedWhole(void) {
  const n256::Synth s;
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    std::vector<uint8_t> unknown(n256::kNPx);
    for (uint32_t i = 0; i < n256::kNPx; ++i)
      unknown[i] = n256::Shade(91, i % n256::kNW, i / n256::kNW);

    n256::Colorize(s.Frame(n256::kMonoTrigger));
    CHECK_EQ(mySerum.frameID, n256::kMonoTrigger);
    CHECK(monochromeMode);
    CHECK_EQ(n256::Colorize(unknown), 0);
    CHECK_EQ(mySerum.frameID, 0xfffffffd);

    n256::Colorize(s.Frame(n256::kBlackTop));
    CHECK_EQ(mySerum.frameID, n256::kBlackTop);
    CHECK(!monochromeMode);
    CHECK_EQ(n256::Colorize(unknown), IDENTIFY_NO_FRAME);
    n256::Unload();
  }
}

// Scene markers are 128x32 frames from the scene generator. In these projects
// they are identified like any other frame, over 16384 bytes: the marker
// followed by zeros. The lookup built at load time has to hash them the same
// way, and must not read past the marker it generated.
static void Test_N256SceneLookup(void) {
  const char* const csv = "7,2,100\n";
  n256::Synth s;
  {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << csv;
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(n256::kScene), 0, n256::kNPx);
    CHECK_EQ(generator.generateFrame(7, 1, s.Native(n256::kScene), 1, true),
             0xffff);
  }
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0, csv)) continue;
    CHECK_EQ(g_serumData.frameIsScene.size(), n256::kFrameCount);
    if (g_serumData.frameIsScene.size() == n256::kFrameCount) {
      CHECK_EQ(g_serumData.frameIsScene[n256::kScene], 1);
      CHECK_EQ(g_serumData.frameIsScene[n256::kStatic], 0);
    }
    if (viaConcentrate) {
      const auto it =
          g_serumData.sceneFrameIdByTriplet.find(MakeSceneTripletKey(7, 1, 1));
      CHECK(it != g_serumData.sceneFrameIdByTriplet.end());
      if (it != g_serumData.sceneFrameIdByTriplet.end())
        CHECK_EQ(it->second, n256::kScene);
    }
    n256::Unload();
  }
}

// The scene search hashes a ROM frame once per mask and shape mode, not once
// per scene frame. Scene frames sharing a pair can still be told apart, a pair
// that found nothing is passed over for the next one, and the search keeps its
// order and its "same frame" result.
static void Test_N256SceneSearchByMaskAndShape(void) {
  const char* const csv = "7,3,100\n";
  // Scene frames in search order: two share the pair (255, 0), the one
  // between them has comparison mask 0.
  const uint32_t sceneFrames[3] = {n256::kMonoTrigger, n256::kScene,
                                   n256::kBlackTop};
  n256::Synth s;
  std::vector<std::vector<uint8_t>> generated;
  {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << csv;
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    for (uint16_t frameIndex = 0; frameIndex < 3; ++frameIndex) {
      std::vector<uint8_t> frame(n256::kNPx, 0);
      CHECK_EQ(generator.generateFrame(7, frameIndex, frame.data(), 1, true),
               0xffff);
      memcpy(s.Native(sceneFrames[frameIndex]), frame.data(), n256::kNPx);
      generated.push_back(frame);
    }
  }
  CHECK(generated[0] != generated[1]);
  CHECK(generated[1] != generated[2]);
  s.compmaskid[n256::kMonoTrigger] = 255;
  s.compmaskid[n256::kScene] = 255;
  s.compmaskid[n256::kBlackTop] = 0;
  std::vector<uint8_t> unknown(n256::kNPx, 1);
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0, csv)) continue;
    for (uint32_t frameId : sceneFrames)
      CHECK_EQ(g_serumData.frameIsScene[frameId], 1);
    if (viaConcentrate) {
      for (uint16_t frameIndex = 0; frameIndex < 3; ++frameIndex) {
        const auto it = g_serumData.sceneFrameIdByTriplet.find(
            MakeSceneTripletKey(7, 1, frameIndex));
        CHECK(it != g_serumData.sceneFrameIdByTriplet.end());
        if (it != g_serumData.sceneFrameIdByTriplet.end())
          CHECK_EQ(it->second, sceneFrames[frameIndex]);
      }
    }
    CHECK_EQ(Identify_Frame(generated[1].data(), true), n256::kScene);
    // From kScene: (255, 0) finds nothing, kMonoTrigger has the same pair and
    // is passed over, mask 0 finds kBlackTop.
    CHECK_EQ(Identify_Frame(generated[2].data(), true), n256::kBlackTop);
    CHECK_EQ(Identify_Frame(generated[0].data(), true), n256::kMonoTrigger);
    CHECK_EQ(Identify_Frame(generated[0].data(), true), IDENTIFY_SAME_FRAME);
    CHECK_EQ(Identify_Frame(unknown.data(), true), IDENTIFY_NO_FRAME);
    n256::Unload();
  }
}

// The same file without the flag is an ordinary 128x32 project with a 256x64
// extra plane, and nothing about it may change: the ROM frame is 128x32, the
// 128x32 plane is rendered from its own data, the extra plane is the scaled
// layer, and sprites are looked for at 128x32.
static void Test_N256FlagOffIsUnchanged(void) {
  n256::Synth s;
  s.is256x64 = false;
  // Without the flag the ROM frame is the first 128x32 of each buffer, the
  // masks are 128x32, and there are no sprites to speak of.
  s.compmasks.assign((size_t)s.ncompmasks * n256::kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    CHECK(!g_serumData.is256x64);
    CHECK_EQ(NativeFrameWidth(), 128);
    CHECK_EQ(NativeFrameHeight(), 32);
    CHECK(!ExtraPlaneIsNative());
    CHECK(upscaleExtraFromOriginal);
    CHECK(mySerum.frame32 != NULL);
    CHECK_EQ(mySerum.width32, 128);
    std::vector<uint8_t> frame(s.Native(n256::kDynamic),
                               s.Native(n256::kDynamic) + n256::kOPx);
    frame.shrink_to_fit();
    Serum_Colorize(frame.data());
    CHECK_EQ(mySerum.frameID, n256::kDynamic);
    CHECK(mySerum.flags & FLAG_RETURNED_32P_FRAME_OK);
    CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
    CHECK_EQ(mySerum.width32, 128);
    const uint8_t* rom = s.Native(n256::kDynamic);
    EXPECT_PLANE32([rom](uint32_t x, uint32_t y) {
      return (uint16_t)(0x0100 + rom[y * n256::kOW + x]);
    });
    n256::Unload();
  }
}

// ---------------------------------------------------------------------------
// Sprites on a 128x32 project whose 64-row output libserum upscales
//
// In layer mode a sprite reaches the 256x64 plane through the 128x32 one: it is
// drawn there, and its region is composited into the extra plane afterwards.
// A sprite with HD art still sends its dynamic pixels that way. So the sprite
// pass has to draw into the 128x32 plane whether or not the caller is given
// that plane, and what it leaves in the extra plane is not something a later
// frame may keep.
// ---------------------------------------------------------------------------

namespace spr32 {

// Where the sprite is found in the ROM frame, and its size there.
static const uint32_t kX = 5, kY = 3, kWid = 4, kHei = 3;
static const uint32_t kTransX = 3, kTransY = 2;  // a transparent sprite pixel
static const uint32_t kDynX = 1, kDynY = 1;      // a dynamic sprite pixel
static const uint8_t kDynShade = 9;              // the ROM shade under it
static const uint16_t kFrameColour = 0x0111;

static uint16_t SpriteColour(uint32_t px, uint32_t py) {
  return (uint16_t)(0x5000 + py * 16 + px);
}
static uint16_t HdColour(uint32_t hx, uint32_t hy) {
  return (uint16_t)(0x9000 + hy * 16 + hx);
}
static uint16_t DynColour(uint8_t shade) { return (uint16_t)(0x7000 + shade); }

static std::vector<uint8_t> g_spriteRom;

// One frame of a single static colour and one sprite, requested the way
// ConfigureRequestedOutputMode() leaves a 128x32 project: `both` is
// `32P | 64P`, otherwise `64P` alone, where the 128x32 plane is rendered as the
// upscale source and not handed to the caller.
static void SetUp(bool both, bool hdArt, uint8_t algorithm) {
  SetUpColorization();
  upscaleExtraFromOriginal = true;
  originalPlaneRequestedByCaller = both;
  isoriginalrequested = both;
  isoriginalfallbackrequested = !both;
  isextrarequested = true;
  runtimeScalingAlgorithm = algorithm;
  const size_t px = (size_t)kW * kCH;
  const std::vector<uint16_t> colours(px, kFrameColour);
  g_serumData.cframes_v2.set(kFrameId, colours.data(), px);

  g_spriteRom.assign(px, 0);
  g_spriteRom[(size_t)(kY + kDynY) * kW + kX + kDynX] = kDynShade;
  romFrameForUpscale = g_spriteRom.data();

  const size_t spritePixels = (size_t)MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT;
  g_serumData.nsprites = 1;
  std::vector<uint8_t> opaque(spritePixels, 0), dynActive(spritePixels, 0);
  const std::vector<uint8_t> dynLayer(spritePixels, 0);
  std::vector<uint16_t> art(spritePixels, 0);
  for (uint32_t y = 0; y < kHei; ++y)
    for (uint32_t x = 0; x < kWid; ++x) {
      if (x == kTransX && y == kTransY) continue;
      opaque[(size_t)y * MAX_SPRITE_WIDTH + x] = 1;
      art[(size_t)y * MAX_SPRITE_WIDTH + x] = SpriteColour(x, y);
    }
  dynActive[(size_t)kDynY * MAX_SPRITE_WIDTH + kDynX] = 1;
  g_serumData.spriteoriginal_opaque.set(0, opaque.data(), spritePixels);
  g_serumData.spritecolored.set(0, art.data(), spritePixels);
  g_serumData.dynaspritemasks.set(0, dynLayer.data(), spritePixels);
  g_serumData.dynaspritemasks_active.set(0, dynActive.data(), spritePixels);
  std::vector<uint16_t> sets(
      (size_t)MAX_DYNA_SETS_PER_SPRITE * g_serumData.nocolors, 0);
  for (uint32_t shade = 0; shade < g_serumData.nocolors; ++shade)
    sets[shade] = DynColour((uint8_t)shade);
  g_serumData.dynasprite4cols.set(0, sets.data(), sets.size());
  if (!hdArt) return;

  FillIndexed<uint8_t>(g_serumData.isextrasprite, {1}, 1, 1);
  std::vector<uint8_t> opaqueHd(spritePixels, 0);
  std::vector<uint16_t> artHd(spritePixels, 0);
  for (uint32_t y = 0; y < kHei * 2; ++y)
    for (uint32_t x = 0; x < kWid * 2; ++x) {
      if (x / 2 == kTransX && y / 2 == kTransY) continue;
      opaqueHd[(size_t)y * MAX_SPRITE_WIDTH + x] = 1;
      artHd[(size_t)y * MAX_SPRITE_WIDTH + x] = HdColour(x, y);
    }
  g_serumData.spritemask_extra_opaque.set(0, opaqueHd.data(), spritePixels,
                                          &g_serumData.isextrasprite);
  g_serumData.spritecolored_extra.set(0, artHd.data(), spritePixels,
                                      &g_serumData.isextrasprite);
}

static void DrawSprite(void) {
  Colorize_Spritev2(g_spriteRom.data(), 0, kX, kY, /*spx=*/0, /*spy=*/0, kWid,
                    kHei, kFrameId);
}

// The sprite pixel a 128x32 position belongs to, or false.
static bool InSprite(uint32_t sx, uint32_t sy, uint32_t* px, uint32_t* py) {
  if (sx < kX || sy < kY || sx >= kX + kWid || sy >= kY + kHei) return false;
  *px = sx - kX;
  *py = sy - kY;
  return !(*px == kTransX && *py == kTransY);
}

static uint16_t Expected32(uint32_t x, uint32_t y) {
  uint32_t px, py;
  if (!InSprite(x, y, &px, &py)) return kFrameColour;
  if (px == kDynX && py == kDynY) return DynColour(kDynShade);
  return SpriteColour(px, py);
}

// With line doubling: twice the position, twice the size, every 128x32 sprite
// pixel a 2x2 block -- or the sprite's own 256x64 picture where it has one,
// except for its dynamic pixel, which always comes through the scaled layer.
static uint16_t Expected64(bool hdArt, uint32_t x, uint32_t y) {
  uint32_t px, py;
  if (!InSprite(x / 2, y / 2, &px, &py)) return kFrameColour;
  if (px == kDynX && py == kDynY) return DynColour(kDynShade);
  return hdArt ? HdColour(x - kX * 2, y - kY * 2) : SpriteColour(px, py);
}

static unsigned Mismatches64(bool hdArt) {
  unsigned bad = 0;
  for (uint32_t y = 0; y < kCH * 2; ++y)
    for (uint32_t x = 0; x < kW * 2; ++x)
      if (mySerum.frame64[(size_t)y * kW * 2 + x] != Expected64(hdArt, x, y))
        ++bad;
  return bad;
}

}  // namespace spr32

// A caller that asks for the 64-row plane only is not handed the 128x32 one,
// but the sprite still has to be drawn into it: that is where the extra plane
// gets it from. Whether the plane is advertised and whether it was rendered
// are different questions, and the sprite pass used to ask the first. A sprite
// without HD art then never appeared at all, and one with HD art lost its
// dynamic pixels.
static void Test_SpriteIsDrawnFor64pOnlyRequest(void) {
  const size_t px = (size_t)kW * kCH;
  for (int hdArt = 0; hdArt < 2; ++hdArt) {
    for (uint8_t algorithm : {(uint8_t)SERUM_SCALING_LINE_DOUBLING,
                              (uint8_t)SERUM_SCALING_SCALE2X}) {
      const bool exact = algorithm == SERUM_SCALING_LINE_DOUBLING;
      // Both planes requested: the reference.
      spr32::SetUp(/*both=*/true, hdArt != 0, algorithm);
      Colorize_Framev2(spr32::g_spriteRom.data(), kFrameId);
      spr32::DrawSprite();
      CHECK(mySerum.flags & FLAG_RETURNED_32P_FRAME_OK);
      CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
      unsigned bad32 = 0;
      for (uint32_t y = 0; y < kCH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
          if (mySerum.frame32[(size_t)y * kW + x] != spr32::Expected32(x, y))
            ++bad32;
      CHECK_EQ(bad32, 0);
      if (exact) CHECK_EQ(spr32::Mismatches64(hdArt != 0), 0);
      const std::vector<uint16_t> reference(mySerum.frame64,
                                            mySerum.frame64 + px * 4);
      TearDownFrame();

      // The 64-row plane alone: the same picture, and still only that plane.
      spr32::SetUp(/*both=*/false, hdArt != 0, algorithm);
      Colorize_Framev2(spr32::g_spriteRom.data(), kFrameId);
      CHECK(!(mySerum.flags & FLAG_RETURNED_32P_FRAME_OK));
      CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
      spr32::DrawSprite();
      CHECK(!(mySerum.flags & FLAG_RETURNED_32P_FRAME_OK));
      CHECK_EQ(mySerum.width32, 0);
      CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
      CHECK_EQ(mySerum.width64, kW * 2);
      if (exact) CHECK_EQ(spr32::Mismatches64(hdArt != 0), 0);
      unsigned differs = 0;
      for (size_t i = 0; i < px * 4; ++i)
        if (mySerum.frame64[i] != reference[i]) ++differs;
      CHECK_EQ(differs, 0);
      TearDownFrame();
    }
  }
}

// A frame's dynamic shadow that falls inside a sprite's rectangle is repainted
// by the sprite's own composite, out of the 128x32 plane. So that plane has to
// hold the shadow by then, for a caller that never sees the plane as well --
// otherwise the composite paints the shadow away wherever the sprite is
// transparent, and the two requests show different pictures.
static void Test_FrameShadowInsideSpriteRegion(void) {
  const size_t px = (size_t)kW * kCH;
  const uint16_t kShadow = 0x0444, kGlyph = 0x0333;
  // A lit dynamic pixel just under the sprite's rectangle, casting its shadow
  // upwards onto the sprite's transparent pixel.
  const uint32_t gx = spr32::kX + spr32::kTransX, gy = spr32::kY + spr32::kHei;
  for (uint8_t algorithm :
       {(uint8_t)SERUM_SCALING_LINE_DOUBLING, (uint8_t)SERUM_SCALING_SCALE2X}) {
    std::vector<uint16_t> reference;
    for (int both = 1; both >= 0; --both) {
      spr32::SetUp(both != 0, /*hdArt=*/false, algorithm);
      std::vector<uint8_t> active(px, 0);
      active[(size_t)gy * kW + gx] = 1;
      std::vector<uint16_t> shadeToColour(16, kGlyph);
      shadeToColour[0] = spr32::kFrameColour;
      GiveFrameADynamicZone(active, /*couche=*/2, shadeToColour);
      std::vector<uint8_t> dir(MAX_DYNA_SETS_PER_FRAME_V2, 0);
      std::vector<uint16_t> col(MAX_DYNA_SETS_PER_FRAME_V2, 0);
      dir[2] = 1u << 1;  // up
      col[2] = kShadow;
      g_serumData.dynashadowsdir.set(kFrameId, dir.data(), dir.size());
      g_serumData.dynashadowscol.set(kFrameId, col.data(), col.size());
      spr32::g_spriteRom[(size_t)gy * kW + gx] = 5;

      Colorize_Framev2(spr32::g_spriteRom.data(), kFrameId);
      spr32::DrawSprite();
      CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
      CHECK_EQ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) != 0, both != 0);
      // The shadow is there, in the block of the transparent sprite pixel.
      unsigned shadow = 0;
      for (uint32_t dy = 0; dy < 2; ++dy)
        for (uint32_t dx = 0; dx < 2; ++dx)
          if (mySerum.frame64[(size_t)((gy - 1) * 2 + dy) * kW * 2 + gx * 2 +
                              dx] == kShadow)
            ++shadow;
      CHECK(shadow > 0);
      if (both) {
        reference.assign(mySerum.frame64, mySerum.frame64 + px * 4);
      } else {
        unsigned differs = 0;
        for (size_t i = 0; i < px * 4; ++i)
          if (mySerum.frame64[i] != reference[i]) ++differs;
        CHECK_EQ(differs, 0);
      }
      TearDownFrame();
    }
  }
}

// A sprite without HD art lands in the extra plane after the frame's composite,
// exactly as HD sprite art does, so the plane is no longer the upscale of the
// frame's own 128x32 picture. The next frame with that same picture -- the
// sprite gone, or somewhere else -- has to derive the plane again, or the
// sprite stays where it was.
static void Test_ScaledSpriteBlocksReuse(void) {
  const size_t at = (size_t)(spr32::kY * 2) * (kW * 2) + spr32::kX * 2;
  for (int both = 0; both < 2; ++both) {
    spr32::SetUp(both != 0, /*hdArt=*/false, SERUM_SCALING_SCALE2X);
    uint8_t* rom = spr32::g_spriteRom.data();
    extraPlaneReuseCount = 0;
    Colorize_Framev2(rom, kFrameId);
    CHECK_EQ(extraPlaneReuseCount, 0);
    // The same picture again, with no sprite: kept, as the rule says.
    Colorize_Framev2(rom, kFrameId);
    CHECK_EQ(extraPlaneReuseCount, 1);
    CHECK_EQ(mySerum.frame64[at], spr32::kFrameColour);
    const std::vector<uint16_t> withoutSprite(
        mySerum.frame64, mySerum.frame64 + (size_t)kW * kCH * 4);

    // Now a frame whose sprite is composited into the plane.
    Colorize_Framev2(rom, kFrameId);
    CHECK_EQ(extraPlaneReuseCount, 2);
    spr32::DrawSprite();
    CHECK_EQ(mySerum.frame64[at + 2], spr32::SpriteColour(1, 0));

    // The sprite is gone and the 128x32 picture is the one from before it.
    Colorize_Framev2(rom, kFrameId);
    CHECK_EQ(extraPlaneReuseCount, 2);
    unsigned left = 0;
    for (size_t i = 0; i < withoutSprite.size(); ++i)
      if (mySerum.frame64[i] != withoutSprite[i]) ++left;
    CHECK_EQ(left, 0);
    TearDownFrame();
  }
}

// The same through the public calls, from the source and from its cROMc:
// a 128x32 project, a frame with no HD content of its own, and a sprite that
// moves inside its bounding box and then goes away while the frame stays the
// same one. Every colour is unique, so nothing is rounded and each 128x32
// pixel is a 2x2 block of the plane, the frame's corners aside.
static void Test_SpriteInLayerModeEndToEnd(void) {
  using namespace n256;
  Synth s;
  s.is256x64 = false;
  // Without the flag the ROM frame is the first 128x32 of each buffer and the
  // masks are 128x32.
  s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  // The sprite frame: nothing lit but one pixel outside the comparison mask,
  // which hides the sprite's bounding box. No HD frame, no HD sprite art.
  const uint32_t bx0 = 10, by0 = 4, bx1 = 100, by1 = 28;
  s.isextraframe[kSprite] = 0;
  s.isextrasprite[0] = 0;
  s.compmaskid[kSprite] = 1;
  for (uint32_t y = by0; y <= by1; ++y)
    for (uint32_t x = bx0; x <= bx1; ++x)
      s.compmasks[(size_t)1 * kOPx + y * kOW + x] = 1;
  s.framesprites[(size_t)kSprite * s.slotsPerFrame] = 0;
  s.SetBB(kSprite, bx0, by0, bx1, by1);
  for (uint32_t y = 0; y < kSprH; ++y)
    for (uint32_t x = 0; x < kSprW; ++x)
      s.spritecolored[y * MAX_SPRITE_WIDTH + x] =
          (uint16_t)(0xD000 + y * 16 + x);
  memset(s.Native(kSprite), 0, kOPx);
  s.Native(kSprite)[30 * kOW + 120] = 2;

  // The ROM frame with the sprite at (sx, sy), or without it.
  const auto romFrame = [&s](bool withSprite, uint32_t sx, uint32_t sy) {
    std::vector<uint8_t> frame(s.Native(kSprite), s.Native(kSprite) + kOPx);
    if (withSprite)
      for (uint32_t y = 0; y < kSprH; ++y)
        for (uint32_t x = 0; x < kSprW; ++x)
          frame[(sy + y) * kOW + sx + x] =
              kSprite0[y][x] == kT ? 3 : kSprite0[y][x];
    frame.shrink_to_fit();
    return frame;
  };
  // What a 128x32 position shows. Sprite pixel (0,0) is dynamic.
  const auto expected32 = [](bool withSprite, uint32_t sx, uint32_t sy,
                             uint32_t x, uint32_t y) {
    const uint16_t under = C32(kSprite, y * kOW + x);
    if (!withSprite || x < sx || y < sy || x >= sx + kSprW || y >= sy + kSprH)
      return under;
    const uint32_t px = x - sx, py = y - sy;
    if (kSprite0[py][px] == kT) return under;
    if (px == 0 && py == 0) return (uint16_t)(0xE000 + kSprite0[0][0]);
    return (uint16_t)(0xD000 + py * 16 + px);
  };

  for (uint8_t flags : {(uint8_t)FLAG_REQUEST_64P_FRAMES, kBothPlanes}) {
    const bool both = flags == kBothPlanes;
    for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
      if (!Load(s, flags, viaConcentrate != 0)) continue;
      CHECK(upscaleExtraFromOriginal);
      // Found at one place, then at another, then not at all.
      const struct {
        bool withSprite;
        uint32_t sx, sy;
      } steps[] = {
          {true, 41, 13}, {true, 70, 9}, {false, 0, 0}, {true, 41, 13}};
      for (const auto& step : steps) {
        std::vector<uint8_t> frame =
            romFrame(step.withSprite, step.sx, step.sy);
        const uint32_t r = Serum_Colorize(frame.data());
        CHECK(r != IDENTIFY_NO_FRAME && r != IDENTIFY_SAME_FRAME);
        CHECK_EQ(mySerum.frameID, kSprite);
        CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
        CHECK_EQ(mySerum.width64, 256);
        CHECK_EQ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) != 0, both);
        CHECK_EQ(mySerum.width32, both ? 128 : 0);
        const bool with = step.withSprite;
        const uint32_t sx = step.sx, sy = step.sy;
        EXPECT_PLANE64([&](uint32_t x, uint32_t y) {
          // Outside the frame is black, so the frame's own four corners are
          // rounded into it.
          if ((x == 0 || x == kNW - 1) && (y == 0 || y == kNH - 1))
            return (uint16_t)0;
          return expected32(with, sx, sy, x / 2, y / 2);
        });
        if (both)
          EXPECT_PLANE32([&](uint32_t x, uint32_t y) {
            return expected32(with, sx, sy, x, y);
          });
      }
      Unload();
    }
  }
}

// A background scene with the game's dynamic text in front of it: a 128x32
// project upscaled to 64 rows. The text has to scale the same in every scene
// step, whatever the scene shows behind it -- a movie changes the colours
// beside the text with every step, and Scale2x rounds a corner or not by
// comparing exactly those, so the text flickered while the scene played. It is
// scaled as on black: a solid corner rounds, a corner of a one pixel stroke
// stays, both judged on the game's ROM frame (the scene steps colorize the
// scene's marker frame, which the corner rule used to read). Scale2x only; a
// real machine line doubles.
static void Test_BackgroundSceneKeepsTextShape(void) {
  using namespace n256;
  const char* const csv = "7,1,100,0,1,1,1,0,0,4\n";  // looping, as background
  Synth s;
  s.is256x64 = false;
  s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  s.isextraframe.assign(s.nframes, 0);
  {
    const std::filesystem::path dir = Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << csv;
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(kScene), 0, kNPx);
    CHECK_EQ(generator.generateFrame(7, 0, s.Native(kScene), 1, true), 0xffff);
  }
  // The scene keeps its colours: one of its own on every pixel, so no two
  // pixels beside the text match.
  //
  // The game frame, dynamic over the whole frame with the scene behind
  // everything unlit, starting scene 7: an L of one pixel wide strokes with
  // its corner at (lx, ly), and a solid block with its top left corner at
  // (bx, by).
  const uint32_t lx = 20, ly = 10, bx = 40, by = 10;
  memset(s.Native(kDynamic), 0, kNPx);
  for (uint32_t i = 0; i < 6; ++i) {
    s.Native(kDynamic)[ly * kOW + lx + i] = 3;
    s.Native(kDynamic)[(ly + i) * kOW + lx] = 3;
  }
  for (uint32_t y = by; y < by + 6; ++y)
    for (uint32_t x = bx; x < bx + 6; ++x) s.Native(kDynamic)[y * kOW + x] = 3;
  s.bgids[kDynamic] = 0;
  memset(&s.bgmask[(size_t)kDynamic * kOPx], 1, kOPx);
  s.triggers[kDynamic] = 7;
  const uint16_t kText = (uint16_t)(0x0100 + 3);

  if (!Load(s, FLAG_REQUEST_64P_FRAMES, false, csv)) return;
  CHECK(upscaleExtraFromOriginal);
  std::vector<uint8_t> game(s.Native(kDynamic), s.Native(kDynamic) + kOPx);
  game.shrink_to_fit();
  Serum_Colorize(game.data());
  CHECK(g_serumData.sceneGenerator->isActive());
  // The outer quadrant of a corner: the text colour where it is kept.
  const auto quadrant = [](uint32_t x, uint32_t y) {
    return mySerum.frame64[(size_t)(y * 2) * (kOW * 2) + x * 2];
  };
  int steps = 0;
  for (int i = 0; i < 4; ++i) {
    sceneNextFrameAtMs = 0;
    const uint32_t r = Serum_Rotate();
    if (!(r & (FLAG_RETURNED_V2_ROTATED32 | FLAG_RETURNED_V2_ROTATED64)))
      continue;
    ++steps;
    // The scene shows behind the text.
    CHECK_EQ(mySerum.frame64[(size_t)(ly * 2 - 2) * (kOW * 2) + lx * 2],
             C32(kScene, (ly - 1) * kOW + lx));
    // The stroke's corner stands, the block's corner is rounded.
    CHECK_EQ(quadrant(lx, ly), kText);
    CHECK(quadrant(bx, by) != kText);
    CHECK_EQ(quadrant(bx + 1, by + 1), kText);
  }
  CHECK(steps > 0);
  Unload();
}

// The same with the text in a dynamic zone of its own, the rest of the frame
// static and unlit: a corner Scale2x rounds then selects a pixel outside the
// zone. Where the HD frame holds content there, the content stands, and where
// it is black the zone keeps its own pixel (a speck along every rounded edge
// otherwise). Behind a background scene the plane held the scene's picture of
// the step, or the step before's output, so the corner rounded where the scene
// was lit and stayed square where it was black: the text flickered at its
// corners while a dark movie played. The corner now rounds to the scene in
// every step. The first colorize, which starts the scene inside its own call,
// scales the same as the steps after it.
static void Test_BackgroundSceneRoundsZoneCorners(void) {
  using namespace n256;
  const char* const csv = "7,1,100,0,1,1,1,0,0,4\n";  // looping, as background
  Synth s;
  s.is256x64 = false;
  s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  s.isextraframe.assign(s.nframes, 0);
  {
    const std::filesystem::path dir = Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << csv;
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(kScene), 0, kNPx);
    CHECK_EQ(generator.generateFrame(7, 0, s.Native(kScene), 1, true), 0xffff);
  }
  // A solid block with its top left corner at (bx, by), the only dynamic zone
  // of the game frame, which starts scene 7 and shows it behind everything
  // unlit. The scene is black around that corner.
  const uint32_t bx = 40, by = 10;
  memset(s.Native(kDynamic), 0, kNPx);
  memset(&s.dynamasks[(size_t)kDynamic * kOPx], 255, kOPx);
  for (uint32_t y = by; y < by + 6; ++y)
    for (uint32_t x = bx; x < bx + 6; ++x) {
      s.Native(kDynamic)[y * kOW + x] = 3;
      s.dynamasks[(size_t)kDynamic * kOPx + y * kOW + x] = 0;
    }
  for (uint32_t y = by - 1; y <= by; ++y)
    for (uint32_t x = bx - 1; x <= bx; ++x)
      s.cframes[(size_t)kScene * kOPx + y * kOW + x] = 0;
  s.bgids[kDynamic] = 0;
  memset(&s.bgmask[(size_t)kDynamic * kOPx], 1, kOPx);
  s.triggers[kDynamic] = 7;
  // The game frame has an HD picture, black: the zone is what covers it.
  s.isextraframe[kDynamic] = 1;
  std::fill_n(&s.cframesx[(size_t)kDynamic * kNPx], kNPx, (uint16_t)0);
  memset(&s.bgmaskx[(size_t)kDynamic * kNPx], 1, kNPx);
  const uint16_t kText = (uint16_t)(0x0100 + 3);

  if (!Load(s, FLAG_REQUEST_64P_FRAMES, false, csv)) return;
  std::vector<uint8_t> game(s.Native(kDynamic), s.Native(kDynamic) + kOPx);
  game.shrink_to_fit();
  // The outer quadrant of the corner, and one inside the block.
  const auto quadrant = [](uint32_t x, uint32_t y) {
    return mySerum.frame64[(size_t)(y * 2) * (kOW * 2) + x * 2];
  };
  Serum_Colorize(game.data());
  CHECK(g_serumData.sceneGenerator->isActive());
  CHECK(quadrant(bx, by) != kText);
  CHECK_EQ(quadrant(bx + 1, by + 1), kText);
  int steps = 0;
  for (int i = 0; i < 4; ++i) {
    sceneNextFrameAtMs = 0;
    const uint32_t r = Serum_Rotate();
    if (!(r & (FLAG_RETURNED_V2_ROTATED32 | FLAG_RETURNED_V2_ROTATED64)))
      continue;
    ++steps;
    CHECK(quadrant(bx, by) != kText);
    CHECK_EQ(quadrant(bx + 1, by + 1), kText);
  }
  CHECK(steps > 0);
  Unload();
}

// Dynamic text in front of a frame background, a 128x32 project upscaled to 64
// rows: the text is scaled as on black and then put on the background, whether
// that is the original background scaled with it or an HD background. Every
// pixel of the original background has a colour of its own, so the two pixels
// beside a corner never matched and Scale2x rounded no corner at all: the text
// came out nearly line doubled in front of any picture with texture. Over an HD
// background the inner corners of a diagonal stayed unfilled as well, because
// the destination pixels that fill them belong to the background. A solid
// corner now rounds to the background and a diagonal's steps are filled with
// the text, on both. Black text too: "on black" means on nothing, and black
// content compared equal to the background and kept its square shape. A black
// shadow is cast by the upscaled text, filled steps included.
static void Test_BackgroundKeepsDynamicShape(void) {
  using namespace n256;
  // A solid block with its top left corner at (bx, by), and a diagonal one
  // pixel wide rising to the right from (dx, dy).
  const uint32_t bx = 40, by = 10, dx = 70, dy = 20;
  const struct {
    bool hd;
    uint8_t shade;  // of the text; set 0 colours shade 1 black
    bool shadow;    // a black shadow to the right
  } cases[] = {{false, 3, false},
               {true, 3, false},
               {false, 1, false},
               {true, 1, false},
               {true, 3, true}};
  for (const auto& c : cases) {
    const bool hd = c.hd;
    const uint16_t kText = c.shade == 1 ? 0 : (uint16_t)(0x0100 + c.shade);
    const uint16_t kShadow = 0;
    Synth s;
    s.is256x64 = false;
    s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
    s.compmaskid.assign(s.nframes, 255);
    s.framesprites.assign(s.framesprites.size(), 255);
    s.isextraframe.assign(s.nframes, 0);
    memset(s.Native(kDynamic), 0, kNPx);
    for (uint32_t y = by; y < by + 6; ++y)
      for (uint32_t x = bx; x < bx + 6; ++x)
        s.Native(kDynamic)[y * kOW + x] = c.shade;
    for (uint32_t i = 0; i < 6; ++i)
      s.Native(kDynamic)[(dy - i) * kOW + dx + i] = c.shade;
    s.dyna4cols[(size_t)kDynamic * MAX_DYNA_SETS_PER_FRAME_V2 * kColors + 1] =
        0;
    if (c.shadow) {
      s.shdir[(size_t)kDynamic * MAX_DYNA_SETS_PER_FRAME_V2] = 0x08;  // right
      s.shcol[(size_t)kDynamic * MAX_DYNA_SETS_PER_FRAME_V2] = kShadow;
    }
    // The whole frame is one dynamic zone with the background behind
    // everything unlit.
    s.bgids[kDynamic] = 0;
    memset(&s.bgmask[(size_t)kDynamic * kOPx], 1, kOPx);
    if (hd) {
      s.isextraframe[kDynamic] = 1;
      memset(&s.bgmaskx[(size_t)kDynamic * kNPx], 1, kNPx);
    }

    if (!Load(s, FLAG_REQUEST_64P_FRAMES, false)) return;
    CHECK(upscaleExtraFromOriginal);
    std::vector<uint8_t> game(s.Native(kDynamic), s.Native(kDynamic) + kOPx);
    game.shrink_to_fit();
    const uint32_t r = Serum_Colorize(game.data());
    CHECK(r != IDENTIFY_NO_FRAME);
    CHECK_EQ(mySerum.frameID, kDynamic);
    CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
    const auto at = [](uint32_t x, uint32_t y) {
      return mySerum.frame64[(size_t)y * (kOW * 2) + x];
    };
    // The block's corner is rounded to the background: the HD background's
    // own pixel, or the original background's pixel beside the corner.
    const uint16_t corner = at(bx * 2, by * 2);
    CHECK(corner != kText);
    if (hd)
      CHECK_EQ(corner, Bg64(by * 2 * (kOW * 2) + bx * 2));
    else
      CHECK_EQ(corner, Bg32(by * kOW + bx - 1));
    // The rest of the corner pixel and the inside of the block are text.
    CHECK_EQ(at(bx * 2 + 1, by * 2), kText);
    CHECK_EQ(at(bx * 2, by * 2 + 1), kText);
    CHECK_EQ(at(bx * 2 + 2, by * 2 + 2), kText);
    // The background pixel right of each step of the diagonal, with the next
    // step above it: its top left quadrant fills the step.
    for (uint32_t i = 1; i < 4; ++i) {
      const uint32_t px = dx + i + 1, py = dy - i;
      CHECK_EQ(at(px * 2, py * 2), kText);
      // Right of the filled step: the background, or the shadow the step
      // casts.
      if (c.shadow)
        CHECK_EQ(at(px * 2 + 1, py * 2), kShadow);
      else
        CHECK(at(px * 2 + 1, py * 2) != kText);
    }
    Unload();
  }
}

// A colorization loaded after another starts with no scene running and no
// trigger reported. A background scene the last one was playing used to stay
// "running": the first frame of the new load that fires the same trigger was
// then taken for its continuation and answered with IDENTIFY_SAME_FRAME, so a
// host that had just loaded showed nothing until the next scene step.
static void Test_LoadForgetsTheRunningScene(void) {
  using namespace n256;
  const char* const csv = "7,1,100,0,1,1,1,0,0,4\n";  // looping, as background
  Synth s;
  s.is256x64 = false;
  s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  s.isextraframe.assign(s.nframes, 0);
  {
    const std::filesystem::path dir = Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << csv;
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(kScene), 0, kNPx);
    CHECK_EQ(generator.generateFrame(7, 0, s.Native(kScene), 1, true), 0xffff);
  }
  // The game frame: a block, with the scene behind everything unlit.
  memset(s.Native(kDynamic), 0, kNPx);
  for (uint32_t y = 10; y < 16; ++y)
    for (uint32_t x = 40; x < 46; ++x) s.Native(kDynamic)[y * kOW + x] = 3;
  s.bgids[kDynamic] = 0;
  memset(&s.bgmask[(size_t)kDynamic * kOPx], 1, kOPx);
  s.triggers[kDynamic] = 7;

  for (int load = 0; load < 2; ++load) {
    if (!LoadUnchecked(s, FLAG_REQUEST_64P_FRAMES, false, csv)) {
      CHECK(false);
      return;
    }
    std::vector<uint8_t> game(s.Native(kDynamic), s.Native(kDynamic) + kOPx);
    game.shrink_to_fit();
    const uint32_t r = Serum_Colorize(game.data());
    CHECK(r != IDENTIFY_NO_FRAME);
    CHECK(r != IDENTIFY_SAME_FRAME);
    CHECK_EQ(lastTriggerID, 7u);
    CHECK(sceneFrameCount > 0);
    Unload();
  }
}

// The steps of a scene: forward, looped or repeated, and back and forth
// (FLAG_SCENE_BACK_AND_FORTH), where a run goes to the last frame and back to
// the second, the next run starts at the first and the last run ends on it.
static void Test_SceneStepsBackAndForth(void) {
  const auto steps = [](uint16_t frames, uint8_t repeat, uint8_t options) {
    sceneFrameCount = frames;
    sceneRepeatCount = repeat;
    sceneOptionFlags = options;
    sceneCurrentFrame = 0;
    sceneBackward = false;
    std::vector<int> shown;
    while (sceneCurrentFrame < sceneFrameCount && shown.size() < 16) {
      shown.push_back(sceneCurrentFrame);
      AdvanceSceneFrame();
    }
    sceneFrameCount = 0;
    sceneRepeatCount = 0;
    sceneOptionFlags = 0;
    sceneCurrentFrame = 0;
    sceneBackward = false;
    return shown;
  };
  using Steps = std::vector<int>;
  const uint8_t both = FLAG_SCENE_BACK_AND_FORTH;
  CHECK(steps(4, 0, 0) == Steps({0, 1, 2, 3}));
  CHECK(steps(3, 2, 0) == Steps({0, 1, 2, 0, 1, 2}));
  CHECK(steps(4, 1, 0) ==
        Steps({0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3}));
  CHECK(steps(4, 0, both) == Steps({0, 1, 2, 3, 2, 1, 0}));
  CHECK(steps(3, 2, both) == Steps({0, 1, 2, 1, 0, 1, 2, 1, 0}));
  CHECK(steps(4, 1, both) ==
        Steps({0, 1, 2, 3, 2, 1, 0, 1, 2, 3, 2, 1, 0, 1, 2, 3}));
  CHECK(steps(2, 1, both) ==
        Steps({0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}));
  CHECK(steps(2, 0, both) == Steps({0, 1, 0}));
  CHECK(steps(1, 0, both) == Steps({0}));
}

// The extra plane's dynamic masks, colours and shadow tables of a 128x32
// project are never read (its 64-row plane is rendered in layer mode, from the
// SD zones and shadows), so a load drops them; the 256x64 plane of an
// is256x64 project keeps them.
static void Test_UnusedExtraDynamicDataIsDropped(void) {
  using namespace n256;
  for (int native = 0; native < 2; ++native) {
    Synth s;
    s.is256x64 = native != 0;
    if (!native) {
      s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
      s.compmaskid.assign(s.nframes, 255);
    }
    for (uint32_t i = 0; i < 40; ++i)
      s.dynamasksx[(size_t)kStatic * kNPx + i] = 1;
    s.shdirx[(size_t)kStatic * MAX_DYNA_SETS_PER_FRAME_V2 + 1] = 0x04;
    if (!Load(s, FLAG_REQUEST_64P_FRAMES, false)) continue;
    if (native) {
      CHECK_EQ(g_serumData.frameHasDynamicExtra[kStatic], 1);
      CHECK(g_serumData.dynamasks_extra.hasData(kStatic));
      CHECK(g_serumData.dynashadowsdir_extra.hasData(kStatic));
    } else {
      CHECK_EQ(g_serumData.frameHasDynamicExtra[kStatic], 0);
      CHECK(!g_serumData.dynamasks_extra.hasData(kStatic));
      CHECK(!g_serumData.dyna4cols_v2_extra.hasData(kStatic));
      CHECK(!g_serumData.dynashadowsdir_extra.hasData(kStatic));
      CHECK(!g_serumData.dynashadowscol_extra.hasData(kStatic));
    }
    Unload();
  }
}

// A monochrome frame paints both planes itself. On a project with an authored
// 64-row plane it writes that plane directly, and the plane is then not the
// upscale of the last colorized picture any more: the frame that ends the
// monochrome stretch -- the same picture again, reached from a ROM frame that
// differs only under the comparison mask -- has to derive it afresh instead of
// keeping the grey one.
static void Test_MonochromeFrameBlocksReuse(void) {
  using namespace n256;
  Synth s;
  s.is256x64 = false;
  s.compmasks.assign((size_t)s.ncompmasks * kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  // A frame with no HD content of its own, so its 64-row plane is derived,
  // and a comparison mask that hides one corner of it.
  s.isextraframe[kStatic] = 0;
  s.compmaskid[kStatic] = 1;
  for (uint32_t y = 20; y < 30; ++y)
    for (uint32_t x = 100; x < 120; ++x)
      s.compmasks[(size_t)1 * kOPx + y * kOW + x] = 1;

  const auto known = [&s](uint8_t hidden) {
    std::vector<uint8_t> frame(s.Native(kStatic), s.Native(kStatic) + kOPx);
    frame[25 * kOW + 110] = hidden;  // under the mask: same frame, new CRC
    frame.shrink_to_fit();
    return frame;
  };
  const auto expectColorized = [&](bool both) {
    CHECK_EQ(mySerum.frameID, kStatic);
    CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
    CHECK_EQ(mySerum.width64, 256);
    EXPECT_PLANE64([](uint32_t x, uint32_t y) {
      if ((x == 0 || x == kNW - 1) && (y == 0 || y == kNH - 1))
        return (uint16_t)0;
      return C32(kStatic, (y / 2) * kOW + x / 2);
    });
    if (both)
      EXPECT_PLANE32(
          [](uint32_t x, uint32_t y) { return C32(kStatic, y * kOW + x); });
  };

  for (uint8_t flags : {(uint8_t)FLAG_REQUEST_64P_FRAMES, kBothPlanes}) {
    const bool both = flags == kBothPlanes;
    for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
      if (!Load(s, flags, viaConcentrate != 0)) continue;
      CHECK(upscaleExtraFromOriginal);
      std::vector<uint8_t> first = known(0);
      uint32_t r = Serum_Colorize(first.data());
      CHECK(r != IDENTIFY_NO_FRAME && r != IDENTIFY_SAME_FRAME);
      expectColorized(both);

      // An unknown frame, shown in grey on both planes.
      Serum_SetMaximumUnknownFramesToSkip(1);
      std::vector<uint8_t> unknown(kOPx, 3);
      unknown[0] = 0;
      unknown.shrink_to_fit();
      r = Serum_Colorize(unknown.data());
      CHECK_EQ(r, 0);
      CHECK_EQ(mySerum.frameID, 0xfffffffd);
      CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
      CHECK_EQ(mySerum.frame64[20 * kNW + 20], grayscale_4[3]);

      // The colorized picture again. Its 128x32 plane is what the 64-row
      // plane was last derived from; the 64-row plane itself is grey.
      std::vector<uint8_t> again = known(1);
      r = Serum_Colorize(again.data());
      CHECK(r != IDENTIFY_NO_FRAME && r != IDENTIFY_SAME_FRAME);
      expectColorized(both);
      Unload();
    }
  }
}

// ---------------------------------------------------------------------------
// Loaded state and output
//
// What a caller can see of a loaded colorization, to compare two loads of the
// same data.

namespace memload {

struct Capture {
  uint8_t loadFlags = 0;
  uint32_t width32 = 0, width64 = 0, ntriggers = 0, nocolors = 0;
  bool has32 = false, has64 = false;
  std::vector<uint8_t> frameIsScene;
  std::vector<uint16_t> spriteCandidateIds;
  std::vector<uint32_t> frameToNormalBucket;
  size_t rotationLookupSize = 0, normalBuckets = 0;
  std::vector<uint32_t> results;
  std::vector<uint8_t> output;

  bool operator==(const Capture& o) const {
    return loadFlags == o.loadFlags && width32 == o.width32 &&
           width64 == o.width64 && ntriggers == o.ntriggers &&
           nocolors == o.nocolors && has32 == o.has32 && has64 == o.has64 &&
           frameIsScene == o.frameIsScene &&
           spriteCandidateIds == o.spriteCandidateIds &&
           frameToNormalBucket == o.frameToNormalBucket &&
           rotationLookupSize == o.rotationLookupSize &&
           normalBuckets == o.normalBuckets && results == o.results &&
           output == o.output;
  }
};

template <typename T>
static void Append(std::vector<uint8_t>& out, const T* data, size_t count) {
  if (!data) return;
  const uint8_t* p = (const uint8_t*)data;
  out.insert(out.end(), p, p + count * sizeof(T));
}

// Everything a caller can see after the load and after each frame.
static Capture Run(const n256::Synth& s, uint32_t framePixels) {
  Capture c;
  c.loadFlags = mySerum.flags;
  c.width32 = mySerum.width32;
  c.width64 = mySerum.width64;
  c.ntriggers = mySerum.ntriggers;
  c.nocolors = mySerum.nocolors;
  c.has32 = mySerum.frame32 != NULL;
  c.has64 = mySerum.frame64 != NULL;
  c.frameIsScene = g_serumData.frameIsScene;
  c.spriteCandidateIds = g_serumData.spriteCandidateIds;
  c.frameToNormalBucket = g_serumData.frameToNormalBucket;
  c.rotationLookupSize = g_serumData.colorRotationLookupByFrameAndColor.size();
  c.normalBuckets = g_serumData.normalIdentifyBuckets.size();
  const uint32_t rotationWords =
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION;
  // The monochrome trigger goes last: it changes what follows.
  std::vector<uint32_t> order;
  for (uint32_t f = 0; f < s.nframes; ++f)
    if (f != n256::kMonoTrigger) order.push_back(f);
  order.push_back(n256::kMonoTrigger);
  order.push_back(n256::kStatic);
  lastTriggerID = 0xffffffff;
  for (uint32_t f : order) {
    std::vector<uint8_t> frame(s.Native(f), s.Native(f) + framePixels);
    frame.shrink_to_fit();
    // The time to the first rotation step depends on the clock; whether there
    // is one does not.
    const uint32_t result = Serum_Colorize(frame.data());
    c.results.push_back(result == IDENTIFY_NO_FRAME ||
                                result == IDENTIFY_SAME_FRAME
                            ? result
                            : (result != 0 ? 1u : 0u));
    c.results.push_back(mySerum.frameID);
    c.results.push_back(mySerum.triggerID);
    c.results.push_back(mySerum.flags);
    c.results.push_back(mySerum.width32);
    c.results.push_back(mySerum.width64);
    if (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) {
      Append(c.output, mySerum.frame32, (size_t)32 * mySerum.width32);
      Append(c.output, mySerum.rotations32, rotationWords);
      Append(c.output, mySerum.rotationsinframe32,
             (size_t)2 * 32 * mySerum.width32);
    }
    if (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) {
      Append(c.output, mySerum.frame64, (size_t)64 * mySerum.width64);
      Append(c.output, mySerum.rotations64, rotationWords);
      Append(c.output, mySerum.rotationsinframe64,
             (size_t)2 * 64 * mySerum.width64);
    }
  }
  return c;
}

static n256::Synth Plain128x32(void) {
  n256::Synth s;
  s.is256x64 = false;
  s.compmasks.assign((size_t)s.ncompmasks * n256::kOPx, 0);
  s.compmaskid.assign(s.nframes, 255);
  s.framesprites.assign(s.framesprites.size(), 255);
  return s;
}

}  // namespace memload

// Scenes set from stored data, as a cROMc load does, start a scene after
// inactivity and hold a last frame as the pup.csv they came from does.
static void Test_SceneDataKeepsAutoStartAndEndHold(void) {
  const std::filesystem::path dir = n256::Dir();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "scene.csv").string();
  {
    std::ofstream out(path);
    out << "5,2,100,1,0,0,1,0,7,0\n6,2,100,0,0,0,1,0,3,0\n";
  }
  SceneGenerator parsed;
  CHECK(parsed.parseCSV(path));
  CHECK_EQ(parsed.getAutoStartTimer(), 7000u);
  CHECK_EQ(parsed.getAutoStartSceneId(), 5);
  SceneGenerator stored;
  stored.setSceneData(parsed.getSceneData());
  CHECK(stored.isActive());
  CHECK_EQ(stored.getAutoStartTimer(), parsed.getAutoStartTimer());
  CHECK_EQ(stored.getAutoStartSceneId(), parsed.getAutoStartSceneId());
  for (uint16_t sceneId : {5, 6}) {
    uint32_t parsedMs = 0, storedMs = 0;
    CHECK_EQ(stored.getSceneEndHoldDurationMs(sceneId, storedMs),
             parsed.getSceneEndHoldDurationMs(sceneId, parsedMs));
    CHECK_EQ(storedMs, parsedMs);
  }
  uint32_t holdMs = 0;
  CHECK(stored.getSceneEndHoldDurationMs(6, holdMs));
  CHECK_EQ(holdMs, 3000u);
  std::filesystem::remove_all(dir);
}

namespace settings {

// A cROM settings block: the scene of "7,2,100" and the given scaling.
static std::vector<uint8_t> Block(uint32_t contents, uint8_t algorithm,
                                  uint8_t shadowOffset) {
  std::vector<uint8_t> payload;
  const auto put = [&payload](const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    payload.insert(payload.end(), p, p + bytes);
  };
  put(&contents, 4);
  if (contents & kCromSettingsScenes) {
    const uint32_t count = 1;
    const uint16_t scene[3] = {7, 2, 100};
    const uint8_t flags[7] = {0, 0, 0, 1, 0, 0, 0};
    put(&count, 4);
    put(scene, sizeof(scene));
    put(flags, sizeof(flags));
  }
  if (contents & kCromSettingsScaling) {
    put(&algorithm, 1);
    put(&shadowOffset, 1);
  }
  std::vector<uint8_t> block;
  const uint32_t magic = kCromSettingsMagic;
  const uint32_t size = (uint32_t)payload.size();
  block.insert(block.end(), (const uint8_t*)&magic, (const uint8_t*)&magic + 4);
  block.insert(block.end(), (const uint8_t*)&size, (const uint8_t*)&size + 4);
  block.insert(block.end(), payload.begin(), payload.end());
  return block;
}

// Writes a pup.csv naming another scene and a scaling.txt asking for the other
// settings, and loads the cROM with its block appended: through
// Serum_LoadFromSource() with that pup.csv, or through Serum_Load() on the
// cROMc written from it, with both sidecars beside the cROMc, unread.
static Serum_Frame_Struc* Load(const std::vector<uint8_t>& crom,
                               bool viaConcentrate) {
  const std::filesystem::path dir = n256::Dir();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / n256::kRom);
  const std::filesystem::path csvPath =
      dir / n256::kRom / (std::string(n256::kRom) + ".pup.csv");
  {
    std::ofstream out(csvPath);
    out << "9,2,100\n";
  }
  {
    std::ofstream out(dir / n256::kRom / "scaling.txt");
    out << "scale2x\nshadow-offset: native\n";
  }
  Serum_SetMaximumUnknownFramesToSkip(0);
  Serum_SetIgnoreUnknownFramesTimeout(0);
  if (!viaConcentrate)
    return source::LoadCrom(crom, n256::kBothPlanes, csvPath.string().c_str());
  if (!source::WriteCromc(crom, dir, n256::kRom)) {
    Serum_Dispose();
    return NULL;
  }
  return Serum_Load(dir.string().c_str(), n256::kRom, n256::kBothPlanes);
}

static bool HasScene(uint16_t sceneId) {
  uint16_t frameCount, duration;
  bool interruptable, immediate;
  uint8_t repeat, options;
  return g_serumData.sceneGenerator->getSceneInfo(
      sceneId, frameCount, duration, interruptable, immediate, repeat, options);
}

}  // namespace settings

// cROM format version 1: up to MAX_SPRITES_PER_FRAME slots per frame, the
// count in the header, and 16-bit sprite IDs. A sprite with an ID beyond the
// old 8-bit range in a slot beyond the old 32 is found, from the source and
// from the cROMc made from it.
static void Test_CromFormat1Sprites(void) {
  n256::Synth s;
  s.SetFormat(1, MAX_SPRITES_PER_FRAME);
  s.CopySprite(0, 256);
  // Slots are filled from the first on (a frame's first empty slot ends
  // them): the shape sprite, not in this frame, in the slots before.
  const uint32_t slot = 100;
  for (uint32_t i = 0; i < slot; ++i)
    s.framesprites[(size_t)n256::kSprite * s.slotsPerFrame + i] = 1;
  s.framesprites[(size_t)n256::kSprite * s.slotsPerFrame + slot] = 256;
  s.SetBB(n256::kSprite, 32, 20, 95, 43, slot);
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    if (!n256::Load(s, n256::kBothPlanes, viaConcentrate != 0)) continue;
    CHECK_EQ(g_serumData.SpritesPerFrame(), (uint32_t)MAX_SPRITES_PER_FRAME);
    CHECK_EQ(g_serumData.nsprites, 257u);
    uint16_t which[MAX_SPRITES_PER_FRAME];
    uint8_t count = 0;
    uint16_t frx[MAX_SPRITES_PER_FRAME], fry[MAX_SPRITES_PER_FRAME],
        spx[MAX_SPRITES_PER_FRAME], spy[MAX_SPRITES_PER_FRAME],
        wid[MAX_SPRITES_PER_FRAME], hei[MAX_SPRITES_PER_FRAME];
    std::vector<uint8_t> frame = s.Frame(n256::kSprite);
    CHECK(Check_Spritesv2(frame.data(), n256::kSprite, which, &count, frx, fry,
                          spx, spy, wid, hei));
    CHECK_EQ(count, 1);
    if (count == 1) {
      CHECK_EQ(which[0], 256);
      CHECK_EQ(frx[0], n256::kSprX);
      CHECK_EQ(fry[0], n256::kSprY);
    }
    n256::Unload();
  }
  // A format version 0 cROM has the old 32 slots.
  n256::Synth old;
  if (n256::Load(old, n256::kBothPlanes, false)) {
    CHECK_EQ(g_serumData.SpritesPerFrame(), (uint32_t)LEGACY_SPRITES_PER_FRAME);
  }
  n256::Unload();
}

// A cROMc before concentrate version 10 has 8-bit sprite IDs and 32 slots per
// frame; it still loads, and its sprites are found.
static void Test_ConcentrateVersion9Sprites(void) {
  const n256::Synth s;
  if (!n256::Load(s, n256::kBothPlanes, true)) return;
  CHECK_EQ(g_serumData.concentrateFileVersion, SERUM_CONCENTRATE_VERSION);
  const std::filesystem::path dir = n256::Dir() / n256::kRom;
  const std::string cromc =
      (dir / (std::string(n256::kRom) + ".cROMc")).string();
  g_serumData.concentrateFileVersion = 9;
  CHECK(g_serumData.SaveToFile(cromc.c_str()));
  Serum_Dispose();
  CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                   n256::kBothPlanes) != NULL);
  CHECK_EQ(g_serumData.concentrateFileVersion, 9);
  CHECK_EQ(g_serumData.SpritesPerFrame(), (uint32_t)LEGACY_SPRITES_PER_FRAME);
  uint16_t which[MAX_SPRITES_PER_FRAME];
  uint8_t count = 0;
  uint16_t frx[MAX_SPRITES_PER_FRAME], fry[MAX_SPRITES_PER_FRAME],
      spx[MAX_SPRITES_PER_FRAME], spy[MAX_SPRITES_PER_FRAME],
      wid[MAX_SPRITES_PER_FRAME], hei[MAX_SPRITES_PER_FRAME];
  std::vector<uint8_t> frame = s.Frame(n256::kSprite);
  CHECK(Check_Spritesv2(frame.data(), n256::kSprite, which, &count, frx, fry,
                        spx, spy, wid, hei));
  CHECK_EQ(count, 1);
  if (count == 1) CHECK_EQ(which[0], 0);
  n256::Unload();
}

// The scenes and scaling settings of a cROM's settings block are the
// colorization's own: a pup.csv handed to the source changes neither, nor do a
// pup.csv and scaling.txt beside the cROMc made from it, which Serum_Load()
// does not read. Without the block, the pup.csv handed to the source applies.
static void Test_CromSettingsBlock(void) {
  n256::Synth s;
  {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << "7,2,100\n";
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(n256::kScene), 0, n256::kNPx);
    CHECK_EQ(generator.generateFrame(7, 1, s.Native(n256::kScene), 1, true),
             0xffff);
  }
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> block = settings::Block(
      kCromSettingsScenes | kCromSettingsScaling, SERUM_SCALING_LINE_DOUBLING,
      SERUM_SHADOW_OFFSET_PROPORTIONAL);
  crom.insert(crom.end(), block.begin(), block.end());
  const auto expectBlock = [](void) {
    CHECK(g_serumData.scenesFromColorization);
    CHECK(g_serumData.scalingFromColorization);
    CHECK(settings::HasScene(7));
    CHECK(!settings::HasScene(9));
    CHECK_EQ(g_serumData.frameIsScene.size(), n256::kFrameCount);
    if (g_serumData.frameIsScene.size() == n256::kFrameCount)
      CHECK_EQ(g_serumData.frameIsScene[n256::kScene], 1);
    CHECK_EQ(g_serumData.scalingAlgorithm, SERUM_SCALING_LINE_DOUBLING);
    CHECK_EQ(g_serumData.shadowOffsetMode, SERUM_SHADOW_OFFSET_PROPORTIONAL);
  };
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    expectBlock();
    if (viaConcentrate) {
      CHECK_EQ(g_serumData.concentrateFileVersion, SERUM_CONCENTRATE_VERSION);
      // The cROMc alone, with both sidecars still beside it.
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
      expectBlock();
    }
    Serum_Dispose();
  }

  // A block that sets nothing leaves the pup.csv handed to the source in
  // charge. Beside a cROMc neither the pup.csv nor the scaling.txt is read.
  std::vector<uint8_t> empty = s.Serialize();
  const std::vector<uint8_t> nothing = settings::Block(0, 0, 0);
  empty.insert(empty.end(), nothing.begin(), nothing.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(empty, viaConcentrate != 0) != NULL);
    CHECK(!g_serumData.scenesFromColorization);
    CHECK(!g_serumData.scalingFromColorization);
    CHECK_EQ(settings::HasScene(9), viaConcentrate == 0);
    CHECK(!settings::HasScene(7));
    if (viaConcentrate) {
      CHECK_EQ(g_serumData.scalingAlgorithm, SERUM_SCALING_SCALE2X);
      CHECK_EQ(g_serumData.shadowOffsetMode, SERUM_SHADOW_OFFSET_NATIVE);
    }
    Serum_Dispose();
  }

  // A block cut short fails the load.
  std::vector<uint8_t> cut = crom;
  cut.resize(cut.size() - 3);
  CHECK(source::LoadCrom(cut, n256::kBothPlanes) == NULL);
  n256::Unload();
}

namespace lights {

// The lights part of a settings block: two effects, channel 0 defaults to
// effect 1; frame kStatic starts effect 0 on channel 0 and a static color on
// channel 1, frame kDynamic turns channel 1 off and leaves channel 0 alone.
static std::vector<uint8_t> Block(void) {
  std::vector<uint8_t> payload;
  const auto put = [&payload](const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    payload.insert(payload.end(), p, p + bytes);
  };
  const auto putU32 = [&put](uint32_t value) { put(&value, 4); };
  const auto putAction = [&put](uint8_t kind, uint16_t effect, uint32_t color) {
    const uint8_t head[2] = {kind, 0};
    put(head, 2);
    put(&effect, 2);
    put(&color, 4);
  };
  putU32(kCromSettingsLights);
  putU32(2);
  for (uint8_t mode : {12, 33}) {
    const uint8_t head[2] = {mode, 0x80};
    const uint16_t speed = 1500;
    const uint32_t duration = mode == 12 ? 2000 : 0;
    const uint32_t colors[3] = {0x00ff0000, 0x0000ff00, 0xff000000};
    const uint8_t tail[4] = {128, 0, 0, 0};
    put(head, 2);
    put(&speed, 2);
    put(&duration, 4);
    put(colors, sizeof(colors));
    put(tail, 4);
  }
  putAction(SERUM_LIGHT_EFFECT, 1, 0);
  for (int i = 1; i < SERUM_LIGHT_CHANNELS; ++i) putAction(0, 0, 0);
  putU32(2);
  putU32(n256::kStatic);
  putAction(SERUM_LIGHT_EFFECT, 0, 0);
  putAction(SERUM_LIGHT_COLOR, 0, 0x00123456);
  putAction(0, 0, 0);
  putAction(0, 0, 0);
  putU32(n256::kDynamic);
  putAction(0, 0, 0);
  putAction(SERUM_LIGHT_OFF, 0, 0);
  putAction(0, 0, 0);
  putAction(0, 0, 0);
  std::vector<uint8_t> block;
  const uint32_t magic = kCromSettingsMagic;
  const uint32_t size = (uint32_t)payload.size();
  block.insert(block.end(), (const uint8_t*)&magic, (const uint8_t*)&magic + 4);
  block.insert(block.end(), (const uint8_t*)&size, (const uint8_t*)&size + 4);
  block.insert(block.end(), payload.begin(), payload.end());
  return block;
}

}  // namespace lights

// Speaker lights from the settings block: the defaults, and the effects the
// frames start, each once while it plays; through a cROMc as well.
static void Test_CromSettingsLights(void) {
  n256::Synth s;
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> block = lights::Block();
  crom.insert(crom.end(), block.begin(), block.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      // The cROMc alone.
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    Serum_Light_Effect effects[SERUM_LIGHT_CHANNELS] = {};
    CHECK_EQ(Serum_GetDefaultLightEffects(effects), 0xfu);
    CHECK_EQ(effects[0].mode, 33);
    CHECK_EQ(effects[0].speed, 1500);
    CHECK_EQ(effects[0].options, 0x80);
    CHECK_EQ(effects[0].brightness, 128);
    CHECK_EQ(effects[0].colors[2], 0xff000000u);
    // A channel without a default is off: static black.
    CHECK_EQ(effects[1].mode, 0);
    CHECK_EQ(effects[1].colors[0], 0u);
    CHECK_EQ(effects[1].brightness, 255);

    CHECK_EQ(Serum_GetLightEffects(effects), 0u);
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(Serum_GetLightEffects(effects), 0x3u);
    CHECK_EQ(effects[0].mode, 12);
    CHECK_EQ(effects[0].durationMs, 2000u);
    CHECK_EQ(effects[1].mode, 0);
    CHECK_EQ(effects[1].colors[0], 0x00123456u);
    CHECK_EQ(Serum_GetLightEffects(effects), 0u);
    // Channel 1 off; channel 0 keeps its effect.
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK_EQ(Serum_GetLightEffects(effects), 0x2u);
    CHECK_EQ(effects[1].colors[0], 0u);
    // kStatic again: channel 0 still plays effect 0, only channel 1 changes.
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(Serum_GetLightEffects(effects), 0x2u);
    // A frame without lights changes nothing.
    n256::Colorize(s.Frame(n256::kBackground));
    CHECK_EQ(Serum_GetLightEffects(effects), 0u);
    Serum_Dispose();
  }

  // Without lights: no defaults.
  CHECK(source::LoadCrom(s.Serialize(), n256::kBothPlanes) != NULL);
  Serum_Light_Effect none[SERUM_LIGHT_CHANNELS] = {};
  CHECK_EQ(Serum_GetDefaultLightEffects(none), 0u);
  Serum_Dispose();

  // An effect index past the effects fails the load.
  std::vector<uint8_t> broken = s.Serialize();
  std::vector<uint8_t> badBlock = block;
  // The default of channel 0: kind at payload offset 4 + 4 + 2 * 24.
  badBlock[8 + 4 + 4 + 2 * 24 + 2] = 7;
  broken.insert(broken.end(), badBlock.begin(), badBlock.end());
  CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  n256::Unload();
}

namespace dof {

struct Event {
  char type;
  int32_t number, value;
  bool hasOff;
  int32_t offValue;
};

// A settings block with the DOF events of the given frames.
static std::vector<uint8_t> Block(
    const std::vector<std::pair<uint32_t, std::vector<Event>>>& frames) {
  std::vector<uint8_t> payload;
  const auto put = [&payload](const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    payload.insert(payload.end(), p, p + bytes);
  };
  const uint32_t contents = kCromSettingsDofEvents;
  const uint32_t count = (uint32_t)frames.size();
  put(&contents, 4);
  put(&count, 4);
  for (const auto& frame : frames) {
    const uint32_t events = (uint32_t)frame.second.size();
    put(&frame.first, 4);
    put(&events, 4);
    for (const Event& event : frame.second) {
      const uint8_t head[4] = {(uint8_t)event.type,
                               (uint8_t)(event.hasOff ? 1 : 0), 0, 0};
      put(head, 4);
      put(&event.number, 4);
      put(&event.value, 4);
      put(&event.offValue, 4);
    }
  }
  std::vector<uint8_t> block;
  const uint32_t magic = kCromSettingsMagic;
  const uint32_t size = (uint32_t)payload.size();
  block.insert(block.end(), (const uint8_t*)&magic, (const uint8_t*)&magic + 4);
  block.insert(block.end(), (const uint8_t*)&size, (const uint8_t*)&size + 4);
  block.insert(block.end(), payload.begin(), payload.end());
  return block;
}

// The pending events as "L12=1 S5=255".
static std::string Fetch(uint32_t capacity = 16) {
  Serum_Dof_Event events[16] = {};
  const uint32_t count = Serum_GetDofEvents(events, capacity);
  std::string text;
  for (uint32_t i = 0; i < count; ++i) {
    if (!text.empty()) text += ' ';
    text += events[i].type + std::to_string(events[i].number) + '=' +
            std::to_string(events[i].value);
  }
  return text;
}

}  // namespace dof

// DOF events from the settings block: a frame emits its events when it is
// shown, not again while it stays; a turn-off value goes out with the next
// frame shown unless that frame sets the element itself. Through a cROMc too;
// events of an unknown kind or frames out of order fail the load.
static void Test_CromSettingsDofEvents(void) {
  n256::Synth s;
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> block = dof::Block(
      {{n256::kStatic, {{'L', 12, 1, true, 0}, {'S', 5, 255, false, 0}}},
       {n256::kDynamic, {{'L', 12, 1, false, 0}, {'D', 33, 7, true, 2}}},
       {n256::kMasked, {{'S', 9, 1, false, 0}}}});
  crom.insert(crom.end(), block.begin(), block.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK_EQ(g_serumData.dofFrames.size(), 3u);
    CHECK(dof::Fetch() == std::string());
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK(dof::Fetch() == std::string("L12=1 S5=255"));
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK(dof::Fetch() == std::string());
    // kDynamic sets L12 itself: no turn-off for it.
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK(dof::Fetch() == std::string("L12=1 D33=7"));
    n256::Colorize(s.Frame(n256::kBackground));
    CHECK(dof::Fetch() == std::string("D33=2"));
    n256::Colorize(s.Frame(n256::kStatic));
    n256::Colorize(s.Frame(n256::kBackground));
    // What does not fit stays for the next call.
    CHECK(dof::Fetch(2) == std::string("L12=1 S5=255"));
    CHECK(dof::Fetch() == std::string("L12=0"));
    // A change under its comparison mask: still the frame, which stays.
    n256::Colorize(s.Frame(n256::kMasked));
    CHECK(dof::Fetch() == std::string("S9=1"));
    std::vector<uint8_t> changed = s.Frame(n256::kMasked);
    changed[63 * n256::kNW + 255] ^= 1;
    CHECK(n256::Colorize(changed) != IDENTIFY_NO_FRAME);
    CHECK(dof::Fetch() == std::string());
    // Reported again (Identify_Frame() does so for a masked frame whose full
    // picture changed): it stays as well.
    QueueFrameDof(n256::kMasked);
    CHECK(dof::Fetch() == std::string());
    Serum_Dispose();
  }
  // Nothing is left over from the colorization before.
  CHECK(settings::Load(crom, false) != NULL);
  n256::Colorize(s.Frame(n256::kStatic));
  Serum_Dispose();
  CHECK(source::LoadCrom(s.Serialize(), n256::kBothPlanes) != NULL);
  CHECK(dof::Fetch() == std::string());
  n256::Colorize(s.Frame(n256::kBackground));
  CHECK(dof::Fetch() == std::string());
  Serum_Dispose();

  for (const auto& bad :
       {dof::Block({{n256::kStatic, {{'l', 12, 1, false, 0}}}}),
        dof::Block({{n256::kStatic, {}}}),
        dof::Block({{n256::kDynamic, {{'L', 1, 1, false, 0}}},
                    {n256::kStatic, {{'L', 2, 1, false, 0}}}}),
        dof::Block({{n256::kFrameCount, {{'L', 1, 1, false, 0}}}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// A frame's PUP, scene and monochrome triggers. A cROM has one trigger per
// frame, split by range: below 50000 the PUP trigger (and still the trigger a
// scene is looked up by), 65431 and 65432 the monochrome triggers, the rest
// the scene trigger. The frame triggers of the settings block give each frame
// all three; such a frame reports its PUP trigger, starts its scene and turns
// the display monochrome at once. Through a cROMc too.
static void Test_CromSettingsFrameTriggers(void) {
  const uint32_t none = 0xffffffff;
  {
    n256::Synth s;
    s.triggers[n256::kStatic] = 123;
    s.triggers[n256::kDynamic] = 50010;
    const std::vector<uint8_t> crom = s.Serialize();
    CHECK(source::LoadCrom(crom, n256::kBothPlanes) != NULL);
    CHECK_EQ(g_serumData.pupTriggerIDs[n256::kStatic][0], 123u);
    CHECK_EQ(g_serumData.triggerIDs[n256::kStatic][0], 123u);
    CHECK_EQ(g_serumData.pupTriggerIDs[n256::kDynamic][0], none);
    CHECK_EQ(g_serumData.triggerIDs[n256::kDynamic][0], 50010u);
    CHECK_EQ(g_serumData.monochromeTriggerIDs[n256::kMonoTrigger][0],
             (uint32_t)MONOCHROME_TRIGGER_ID);
    CHECK_EQ(g_serumData.triggerIDs[n256::kMonoTrigger][0], none);
    CHECK_EQ(mySerum.ntriggers, 1u);
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(mySerum.triggerID, 123u);
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK_EQ(mySerum.triggerID, none);
    CHECK_EQ(lastTriggerID, 50010u);
    Serum_Dispose();
  }

  struct Triggers {
    uint32_t frameId, pup, scene, monochrome;
  };
  const auto block = [](const std::vector<Triggers>& frames) {
    std::vector<uint8_t> payload;
    const auto putU32 = [&payload](uint32_t value) {
      payload.insert(payload.end(), (const uint8_t*)&value,
                     (const uint8_t*)&value + 4);
    };
    putU32(kCromSettingsScenes | kCromSettingsFrameTriggers);
    putU32(1);
    const uint16_t scene[3] = {7, 2, 100};
    const uint8_t flags[7] = {1, 1, 0, 1, 0, 0, 0};  // interrupted, at once
    payload.insert(payload.end(), (const uint8_t*)scene,
                   (const uint8_t*)scene + sizeof(scene));
    payload.insert(payload.end(), flags, flags + sizeof(flags));
    putU32((uint32_t)frames.size());
    for (const Triggers& frame : frames) {
      putU32(frame.frameId);
      putU32(frame.pup);
      putU32(frame.scene);
      putU32(frame.monochrome);
    }
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  n256::Synth s;
  {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << "7,2,100\n";
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(n256::kScene), 0, n256::kNPx);
    CHECK_EQ(generator.generateFrame(7, 1, s.Native(n256::kScene), 1, true),
             0xffff);
  }
  // The frame block's triggers are ignored: kMonoTrigger has none here.
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> all =
      block({{n256::kStatic, 123, 7, MONOCHROME_TRIGGER_ID},
             {n256::kDynamic, 124, none, none}});
  crom.insert(crom.end(), all.begin(), all.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK_EQ(g_serumData.monochromeTriggerIDs[n256::kMonoTrigger][0], none);
    CHECK_EQ(mySerum.ntriggers, 2u);
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(mySerum.triggerID, 123u);
    CHECK_EQ(lastTriggerID, 7u);
    CHECK(sceneFrameCount > 0);
    CHECK(monochromeMode);
    n256::Colorize(s.Frame(n256::kDynamic));
    CHECK_EQ(mySerum.triggerID, 124u);
    CHECK(!monochromeMode);
    Serum_Dispose();
  }

  for (const auto& bad :
       {block({{n256::kStatic, 50000, none, none}}),
        block({{n256::kStatic, none, MONOCHROME_PALETTE_TRIGGER_ID, none}}),
        block({{n256::kStatic, none, none, 1234}}),
        block(
            {{n256::kDynamic, 1, none, none}, {n256::kStatic, 2, none, none}}),
        block({{n256::kFrameCount, 1, none, none}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// A scene variant plays the frames of its base scene with its own settings:
// scene 8 plays the frames of scene 7, here at another speed. The variant takes
// the base's frame count. Through a cROMc too; a variant of a scene that is
// missing or a variant itself fails the load.
static void Test_CromSettingsSceneVariants(void) {
  const uint32_t none = 0xffffffff;
  const auto block = [none](std::vector<std::pair<uint16_t, uint16_t>> bases) {
    std::vector<uint8_t> payload;
    const auto put = [&payload](const void* data, size_t bytes) {
      const uint8_t* p = (const uint8_t*)data;
      payload.insert(payload.end(), p, p + bytes);
    };
    const auto putU32 = [&put](uint32_t value) { put(&value, 4); };
    const auto putU16 = [&put](uint16_t value) { put(&value, 2); };
    putU32(kCromSettingsScenes | kCromSettingsSceneFrames |
           kCromSettingsFrameTriggers | kCromSettingsSceneVariants);
    // Scenes: 7 with two frames at 100 ms, 8 at 40 ms (its frame count of 1
    // is replaced by the base's); both can be interrupted and start at once.
    putU32(3);
    for (const uint16_t id : {7, 8, 9}) {
      putU16(id);
      putU16(id == 7 ? 2 : 1);
      putU16(id == 7 ? 100 : 40);
      const uint8_t flags[7] = {1, 1, 0, 1, 0, 0, 0};
      put(flags, sizeof(flags));
    }
    // Scene frames: kBackground and kScene are frames 0 and 1 of scene 7.
    putU32(2);
    for (const uint32_t frame :
         {(uint32_t)n256::kBackground, (uint32_t)n256::kScene}) {
      putU32(frame);
      putU16(7);
      putU16(frame == n256::kScene ? 1 : 0);
      const uint8_t group[2] = {1, 0};
      put(group, 2);
    }
    // kStatic starts scene 8.
    putU32(1);
    putU32(n256::kStatic);
    putU32(none);
    putU32(8);
    putU32(none);
    putU32((uint32_t)bases.size());
    for (const auto& base : bases) {
      putU16(base.first);
      putU16(base.second);
    }
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  n256::Synth s;
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> variants = block({{8, 7}});
  crom.insert(crom.end(), variants.begin(), variants.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK_EQ(g_serumData.sceneGenerator->framesSceneId(8), 7);
    CHECK_EQ(g_serumData.sceneGenerator->framesSceneId(7), 7);
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(lastTriggerID, 8u);
    CHECK_EQ(sceneFrameCount, 2);
    CHECK_EQ(sceneDurationPerFrame, 40);
    CHECK_EQ(mySerum.frameID, (uint32_t)n256::kBackground);
    Serum_Dispose();
  }
  for (const auto& bad :
       {block({{8, 6}}), block({{8, 8}}), block({{8, 7}, {9, 8}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// A scene can name the scene that starts when it has finished: scene 7 (two
// frames at 100 ms) is followed by scene 8, a variant of it at 40 ms. The last
// frame of 7 shows for its time, then 8 starts in place of 7's finish mode and
// shows its first frame at once. Through a cROMc too; a follow-up that is
// missing or the scene itself fails the load.
static void Test_CromSettingsSceneFollowUps(void) {
  const uint32_t none = 0xffffffff;
  const auto block =
      [none](std::vector<std::pair<uint16_t, uint16_t>> followUps) {
        std::vector<uint8_t> payload;
        const auto put = [&payload](const void* data, size_t bytes) {
          const uint8_t* p = (const uint8_t*)data;
          payload.insert(payload.end(), p, p + bytes);
        };
        const auto putU32 = [&put](uint32_t value) { put(&value, 4); };
        const auto putU16 = [&put](uint16_t value) { put(&value, 2); };
        putU32(kCromSettingsScenes | kCromSettingsSceneFrames |
               kCromSettingsFrameTriggers | kCromSettingsSceneVariants |
               kCromSettingsSceneFollowUps);
        // Scenes 7 and 8; neither can be interrupted, neither starts at once.
        putU32(2);
        for (const uint16_t id : {7, 8}) {
          putU16(id);
          putU16(2);
          putU16(id == 7 ? 100 : 40);
          const uint8_t flags[7] = {0, 0, 0, 1, 0, 0, 0};
          put(flags, sizeof(flags));
        }
        // Scene frames: kBackground and kScene are frames 0 and 1 of scene 7.
        putU32(2);
        for (const uint32_t frame :
             {(uint32_t)n256::kBackground, (uint32_t)n256::kScene}) {
          putU32(frame);
          putU16(7);
          putU16(frame == n256::kScene ? 1 : 0);
          const uint8_t group[2] = {1, 0};
          put(group, 2);
        }
        // kStatic starts scene 7.
        putU32(1);
        putU32(n256::kStatic);
        putU32(none);
        putU32(7);
        putU32(none);
        // Scene 8 plays the frames of 7.
        putU32(1);
        putU16(8);
        putU16(7);
        putU32((uint32_t)followUps.size());
        for (const auto& followUp : followUps) {
          putU16(followUp.first);
          putU16(followUp.second);
        }
        std::vector<uint8_t> result;
        const uint32_t magic = kCromSettingsMagic;
        const uint32_t size = (uint32_t)payload.size();
        result.insert(result.end(), (const uint8_t*)&magic,
                      (const uint8_t*)&magic + 4);
        result.insert(result.end(), (const uint8_t*)&size,
                      (const uint8_t*)&size + 4);
        result.insert(result.end(), payload.begin(), payload.end());
        return result;
      };
  n256::Synth s;
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> followUps = block({{7, 8}});
  crom.insert(crom.end(), followUps.begin(), followUps.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK_EQ(g_serumData.sceneGenerator->nextSceneId(7), 8);
    CHECK_EQ(g_serumData.sceneGenerator->nextSceneId(8), -1);
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(lastTriggerID, 7u);
    CHECK_EQ(sceneFollowUpId, 8);
    // The two frames of scene 7.
    for (const int frame : {n256::kBackground, n256::kScene}) {
      sceneNextFrameAtMs = 0;
      const uint32_t result = Serum_RenderScene();
      CHECK(result & FLAG_RETURNED_V2_SCENE);
      CHECK_EQ(mySerum.frameID, (uint32_t)frame);
    }
    // The last one shows for its 100 ms, as the frame of a running scene.
    CHECK(sceneEndHoldUntilMs > 0);
    CHECK_EQ(mySerum.rotationtimer, 100u);
    CHECK_EQ(lastTriggerID, 7u);
    CHECK(Serum_RenderScene() & FLAG_RETURNED_V2_SCENE);
    CHECK_EQ(lastTriggerID, 7u);
    // Then scene 8 starts with its first frame, at its own speed.
    sceneEndHoldUntilMs = 1;
    CHECK(Serum_RenderScene() & FLAG_RETURNED_V2_SCENE);
    CHECK_EQ(lastTriggerID, 8u);
    CHECK_EQ(sceneDurationPerFrame, 40);
    CHECK_EQ(mySerum.frameID, (uint32_t)n256::kBackground);
    CHECK_EQ(sceneCurrentFrame, 1);
    CHECK_EQ(sceneFollowUpId, -1);
    // Scene 8 has no follow-up: it ends as scenes end.
    sceneNextFrameAtMs = 0;
    Serum_RenderScene();
    CHECK_EQ(mySerum.frameID, (uint32_t)n256::kScene);
    CHECK_EQ(sceneEndHoldUntilMs, 0u);
    CHECK_EQ(sceneFrameCount, 0);
    Serum_Dispose();
  }
  for (const auto& bad : {block({{7, 6}}), block({{7, 7}}), block({{6, 7}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// A scene frame can show for a time of its own: scene 7 (two frames at
// 100 ms) shows its first frame for 250 ms and its last for 300 ms, which is
// also how long the last frame holds before the follow-up, scene 8, starts.
// Scene 8 is a variant of 7 at 40 ms with durations of its own: its first
// frame shows for 20 ms, not 250. Through a cROMc too; a duration of a frame,
// group or scene the colorization does not have, or of 0 ms, fails the load.
static void Test_CromSettingsSceneFrameDurations(void) {
  const uint32_t none = 0xffffffff;
  struct Duration {
    uint16_t sceneId;
    uint8_t group;
    uint16_t frameIndex;
    uint16_t durationMs;
  };
  const auto block = [none](std::vector<Duration> durations) {
    std::vector<uint8_t> payload;
    const auto put = [&payload](const void* data, size_t bytes) {
      const uint8_t* p = (const uint8_t*)data;
      payload.insert(payload.end(), p, p + bytes);
    };
    const auto putU32 = [&put](uint32_t value) { put(&value, 4); };
    const auto putU16 = [&put](uint16_t value) { put(&value, 2); };
    const auto putU8 = [&put](uint8_t value) { put(&value, 1); };
    putU32(kCromSettingsScenes | kCromSettingsSceneFrames |
           kCromSettingsFrameTriggers | kCromSettingsSceneVariants |
           kCromSettingsSceneFollowUps | kCromSettingsSceneFrameDurations);
    // Scenes 7 and 8; neither can be interrupted, neither starts at once.
    putU32(2);
    for (const uint16_t id : {7, 8}) {
      putU16(id);
      putU16(2);
      putU16(id == 7 ? 100 : 40);
      const uint8_t flags[7] = {0, 0, 0, 1, 0, 0, 0};
      put(flags, sizeof(flags));
    }
    // Scene frames: kBackground and kScene are frames 0 and 1 of scene 7.
    putU32(2);
    for (const uint32_t frame :
         {(uint32_t)n256::kBackground, (uint32_t)n256::kScene}) {
      putU32(frame);
      putU16(7);
      putU16(frame == n256::kScene ? 1 : 0);
      const uint8_t group[2] = {1, 0};
      put(group, 2);
    }
    // kStatic starts scene 7.
    putU32(1);
    putU32(n256::kStatic);
    putU32(none);
    putU32(7);
    putU32(none);
    // Scene 8 plays the frames of 7, and follows it.
    putU32(1);
    putU16(8);
    putU16(7);
    putU32(1);
    putU16(7);
    putU16(8);
    putU32((uint32_t)durations.size());
    for (const Duration& duration : durations) {
      putU16(duration.sceneId);
      putU8(duration.group);
      putU8(0);
      putU16(duration.frameIndex);
      putU16(duration.durationMs);
    }
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  n256::Synth s;
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> durations =
      block({{7, 1, 0, 250}, {7, 1, 1, 300}, {8, 1, 0, 20}});
  crom.insert(crom.end(), durations.begin(), durations.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK_EQ(g_serumData.sceneGenerator->frameDurationMs(7, 1, 0, 100), 250);
    CHECK_EQ(g_serumData.sceneGenerator->frameDurationMs(8, 1, 1, 40), 40);
    n256::Colorize(s.Frame(n256::kStatic));
    CHECK_EQ(lastTriggerID, 7u);
    // The first frame shows for its 250 ms: asked again at once, the scene
    // says to wait longer than the scene's 100 ms.
    sceneNextFrameAtMs = 0;
    uint32_t result = Serum_RenderScene();
    CHECK(result & FLAG_RETURNED_V2_SCENE);
    CHECK_EQ(mySerum.frameID, (uint32_t)n256::kBackground);
    CHECK_EQ(mySerum.rotationtimer, 250u);
    result = Serum_RenderScene();
    CHECK(result & FLAG_RETURNED_V2_SCENE);
    CHECK((result & 0xffff) > 100);
    CHECK_EQ(sceneCurrentFrame, 1);
    // The last frame holds for its own 300 ms before the follow-up starts.
    sceneNextFrameAtMs = 0;
    Serum_RenderScene();
    CHECK_EQ(mySerum.frameID, (uint32_t)n256::kScene);
    CHECK(sceneEndHoldUntilMs > 0);
    CHECK_EQ(mySerum.rotationtimer, 300u);
    // Scene 8 shows the same first frame for its own 20 ms.
    sceneEndHoldUntilMs = 1;
    CHECK(Serum_RenderScene() & FLAG_RETURNED_V2_SCENE);
    CHECK_EQ(lastTriggerID, 8u);
    CHECK_EQ(mySerum.frameID, (uint32_t)n256::kBackground);
    CHECK_EQ(mySerum.rotationtimer, 20u);
    Serum_Dispose();
  }
  for (const auto& bad : {block({{7, 1, 2, 50}}), block({{7, 2, 0, 50}}),
                          block({{6, 1, 0, 50}}), block({{7, 1, 0, 0}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// A scene that starts with the next frame waits after its triggering frame,
// however long, and starts on the next frame other than that one: always
// when it cannot be interrupted, otherwise only on a frame that is not
// identified itself. Serum_Scene_Trigger() starts it after its first frame.
static void Test_CromSettingsSceneStartsWithNextFrame(void) {
  const uint32_t none = 0xffffffff;
  const auto block = [none](bool interruptable) {
    std::vector<uint8_t> payload;
    const auto put = [&payload](const void* data, size_t bytes) {
      const uint8_t* p = (const uint8_t*)data;
      payload.insert(payload.end(), p, p + bytes);
    };
    const auto putU32 = [&put](uint32_t value) { put(&value, 4); };
    const auto putU16 = [&put](uint16_t value) { put(&value, 2); };
    putU32(kCromSettingsScenes | kCromSettingsSceneFrames |
           kCromSettingsFrameTriggers);
    // Scene 7 starts with the next frame; scene 8 has a start mode this
    // library does not know, which starts immediately.
    putU32(2);
    for (const uint16_t id : {7, 8}) {
      putU16(id);
      putU16(2);
      putU16(100);
      const uint8_t flags[7] = {(uint8_t)(interruptable ? 1 : 0),
                                (uint8_t)(id == 7 ? 2 : 9),
                                0,
                                1,
                                0,
                                0,
                                0};
      put(flags, sizeof(flags));
    }
    // Scene frames: kBackground and kScene are frames 0 and 1 of scene 7.
    putU32(2);
    for (const uint32_t frame :
         {(uint32_t)n256::kBackground, (uint32_t)n256::kScene}) {
      putU32(frame);
      putU16(7);
      putU16(frame == n256::kScene ? 1 : 0);
      const uint8_t group[2] = {1, 0};
      put(group, 2);
    }
    // kStatic starts scene 7.
    putU32(1);
    putU32(n256::kStatic);
    putU32(none);
    putU32(7);
    putU32(none);
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  std::vector<uint8_t> unknown(n256::kNPx);
  for (uint32_t i = 0; i < n256::kNPx; ++i)
    unknown[i] = n256::Shade(77, i % n256::kNW, i / n256::kNW);
  n256::Synth s;
  enum Next { kUnknownFrame, kIdentifiedFrame, kSceneTrigger };
  for (int interruptable = 0; interruptable < 2; ++interruptable) {
    std::vector<uint8_t> crom = s.Serialize();
    const std::vector<uint8_t> settings = block(interruptable != 0);
    crom.insert(crom.end(), settings.begin(), settings.end());
    for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
      for (const Next next : {kUnknownFrame, kIdentifiedFrame, kSceneTrigger}) {
        CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
        if (viaConcentrate) {
          Serum_Dispose();
          CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                           n256::kBothPlanes) != NULL);
        }
        Serum_SetMaximumUnknownFramesToSkip(0);
        CHECK_EQ(g_serumData.sceneGenerator->getSceneStartMode(7),
                 SERUM_SCENE_START_WITH_NEXT_FRAME);
        CHECK_EQ(g_serumData.sceneGenerator->getSceneStartMode(8),
                 SERUM_SCENE_START_IMMEDIATELY);
        // The triggering frame shows, with no timer: nothing plays yet.
        uint32_t result = n256::Colorize(s.Frame(n256::kStatic));
        CHECK_EQ(lastTriggerID, 7u);
        CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
        CHECK_EQ(result & FLAG_RETURNED_V2_SCENE, 0u);
        CHECK_EQ(mySerum.rotationtimer, 0u);
        CHECK_EQ(scenePendingId, 7);
        CHECK_EQ(sceneFrameCount, 0);
        // The same frame again keeps the scene waiting.
        n256::Colorize(s.Frame(n256::kStatic));
        CHECK_EQ(scenePendingId, 7);
        CHECK_EQ(sceneFrameCount, 0);
        if (next == kSceneTrigger) {
          result = Serum_Scene_Trigger(7);
          CHECK(result & FLAG_RETURNED_V2_SCENE);
          CHECK_EQ(result & 0xffff, 100u);
          CHECK_EQ(scenePendingId, -1);
          CHECK_EQ(sceneCurrentFrame, 0);
          n256::Unload();
          continue;
        }
        result = n256::Colorize(
            next == kUnknownFrame ? unknown : s.Frame(n256::kDynamic));
        CHECK_EQ(scenePendingId, -1);
        if (next == kIdentifiedFrame && interruptable) {
          // An identified frame drops an interruptable scene.
          CHECK_EQ(mySerum.frameID, (uint32_t)n256::kDynamic);
          CHECK_EQ(result & FLAG_RETURNED_V2_SCENE, 0u);
          CHECK_EQ(sceneFrameCount, 0);
        } else {
          // The scene's first frame replaces the frame, for its duration.
          CHECK(result & FLAG_RETURNED_V2_SCENE);
          CHECK_EQ(mySerum.frameID, (uint32_t)n256::kBackground);
          CHECK_EQ(sceneFrameCount, 2);
          CHECK_EQ(mySerum.rotationtimer, 100u);
        }
        n256::Unload();
      }
    }
  }
}

// A cROMc stores each frame of a scene group after the first as the
// difference to the frame before it, on each plane where that is smaller, and
// reads back the frames' colours. The cROM itself has them whole. A cROMc of
// an earlier version cannot hold them.
static void Test_ConcentrateStoresSceneFramesAsDifferences(void) {
  std::vector<uint8_t> payload;
  const auto put = [&payload](const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    payload.insert(payload.end(), p, p + bytes);
  };
  const auto putU32 = [&put](uint32_t value) { put(&value, 4); };
  const auto putU16 = [&put](uint16_t value) { put(&value, 2); };
  putU32(kCromSettingsScenes | kCromSettingsSceneFrames);
  // Scene 7: kBackground, then kScene.
  putU32(1);
  putU16(7);
  putU16(2);
  putU16(100);
  const uint8_t flags[7] = {1, 1, 0, 1, 0, 0, 0};
  put(flags, sizeof(flags));
  putU32(2);
  for (const uint32_t frame :
       {(uint32_t)n256::kBackground, (uint32_t)n256::kScene}) {
    putU32(frame);
    putU16(7);
    putU16(frame == n256::kScene ? 1 : 0);
    const uint8_t group[2] = {1, 0};
    put(group, 2);
  }
  std::vector<uint8_t> block;
  const uint32_t magic = kCromSettingsMagic;
  const uint32_t size = (uint32_t)payload.size();
  block.insert(block.end(), (const uint8_t*)&magic, (const uint8_t*)&magic + 4);
  block.insert(block.end(), (const uint8_t*)&size, (const uint8_t*)&size + 4);
  block.insert(block.end(), payload.begin(), payload.end());

  // Colours that change in a few places from the first frame to the second.
  n256::Synth s;
  uint32_t seed = 4711;
  const auto next = [&seed]() {
    seed = seed * 1664525u + 1013904223u;
    return (uint16_t)(seed >> 16);
  };
  const auto fill = [&](std::vector<uint16_t>& plane, size_t px) {
    uint16_t* first = &plane[(size_t)n256::kBackground * px];
    uint16_t* second = &plane[(size_t)n256::kScene * px];
    for (size_t i = 0; i < px; ++i) first[i] = next();
    memcpy(second, first, px * 2);
    for (int k = 0; k < 20; ++k) second[next() % px] = next();
  };
  fill(s.cframes, n256::kOPx);
  fill(s.cframesx, n256::kNPx);
  const auto colours = [](const std::vector<uint16_t>& plane, uint32_t frame,
                          size_t px) {
    return std::vector<uint16_t>(plane.begin() + (size_t)frame * px,
                                 plane.begin() + (size_t)(frame + 1) * px);
  };
  const auto expectFrames = [&]() {
    for (const uint32_t frame :
         {(uint32_t)n256::kBackground, (uint32_t)n256::kScene}) {
      CHECK(colours(s.cframes, frame, n256::kOPx) ==
            std::vector<uint16_t>(g_serumData.cframes_v2[frame],
                                  g_serumData.cframes_v2[frame] + n256::kOPx));
      CHECK(colours(s.cframesx, frame, n256::kNPx) ==
            std::vector<uint16_t>(
                g_serumData.cframes_v2_extra[frame],
                g_serumData.cframes_v2_extra[frame] + n256::kNPx));
    }
  };
  std::vector<uint8_t> crom = s.Serialize();
  crom.insert(crom.end(), block.begin(), block.end());

  CHECK(settings::Load(crom, false) != NULL);
  CHECK(!g_serumData.cframes_v2.hasDifferences());
  CHECK(!g_serumData.cframes_v2_extra.hasDifferences());
  expectFrames();
  Serum_Dispose();

  CHECK(settings::Load(crom, true) != NULL);
  Serum_Dispose();
  CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                   n256::kBothPlanes) != NULL);
  CHECK_EQ(g_serumData.concentrateFileVersion, SERUM_CONCENTRATE_VERSION);
  for (const auto* plane :
       {&g_serumData.cframes_v2, &g_serumData.cframes_v2_extra}) {
    CHECK(plane->isStoredAsDifference(n256::kScene));
    CHECK(!plane->isStoredAsDifference(n256::kBackground));
  }
  expectFrames();

  const std::string older = (n256::Dir() / "older.cROMc").string();
  g_serumData.concentrateFileVersion = 9;
  CHECK(!g_serumData.SaveToFile(older.c_str()));
  n256::Unload();
}

// Sprite offsets from the settings block: the sprite of frame kSprite, found
// at (61,37) in its bounding box (32,20)-(95,43), is drawn moved by the offset
// of its slot; its dynamic pixel takes the ROM shade where it was found, the
// place it was found shows the frame's own colors. Cut where it leaves the
// frame. Directly and through a cROMc; a zero offset, a slot or frame out of
// range and slots out of order fail the load.
static void Test_CromSettingsSpriteOffsets(void) {
  struct Entry {
    uint32_t frame;
    uint8_t slot;
    int16_t x, y;
  };
  const auto block = [](std::vector<Entry> entries) {
    std::vector<uint8_t> payload;
    const auto put = [&payload](const void* data, size_t bytes) {
      const uint8_t* p = (const uint8_t*)data;
      payload.insert(payload.end(), p, p + bytes);
    };
    const uint32_t contents = kCromSettingsSpriteOffsets;
    const uint32_t count = (uint32_t)entries.size();
    put(&contents, 4);
    put(&count, 4);
    for (const Entry& entry : entries) {
      const uint8_t zero = 0;
      put(&entry.frame, 4);
      put(&entry.slot, 1);
      put(&zero, 1);
      put(&entry.x, 2);
      put(&entry.y, 2);
    }
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  n256::Synth s;
  // Moved right and up; then so far right that only its first three columns
  // are in the frame.
  const int16_t moves[2][2] = {{100, -5}, {192, 0}};
  for (const auto& move : moves) {
    std::vector<uint8_t> crom = s.Serialize();
    const std::vector<uint8_t> offsets =
        block({{(uint32_t)n256::kSprite, 0, move[0], move[1]}});
    crom.insert(crom.end(), offsets.begin(), offsets.end());
    for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
      CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
      if (viaConcentrate) {
        Serum_Dispose();
        CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                         FLAG_REQUEST_64P_FRAMES) != NULL);
      }
      CHECK_EQ(g_serumData.spriteOffsets.size(), 1u);
      n256::Colorize(s.Frame(n256::kSprite));
      CHECK_EQ(mySerum.frameID, n256::kSprite);
      const uint32_t sx = n256::kSprX + move[0], sy = n256::kSprY + move[1];
      EXPECT_PLANE64([sx, sy](uint32_t x, uint32_t y) {
        return N256SpritePlane64(sx, sy, x, y);
      });
      Serum_Dispose();
    }
  }
  const uint32_t frame = n256::kSprite;
  for (const auto& bad :
       {block({{frame, 0, 0, 0}}), block({{frame, 1, 4, 0}, {frame, 0, 4, 0}}),
        block({{frame, (uint8_t)LEGACY_SPRITES_PER_FRAME, 4, 0}}),
        block({{1000000, 0, 4, 0}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// The original-only dynamic sets from the settings block, directly and through
// a cROMc; a mask of 0 or frames out of order fail the load.
static void Test_CromSettingsOriginalOnlySets(void) {
  n256::Synth s;
  const auto block = [](std::vector<std::pair<uint32_t, uint32_t>> frames) {
    std::vector<uint8_t> payload;
    const auto putU32 = [&payload](uint32_t value) {
      payload.insert(payload.end(), (const uint8_t*)&value,
                     (const uint8_t*)&value + 4);
    };
    putU32(kCromSettingsOriginalOnlySets);
    putU32((uint32_t)frames.size());
    for (const auto& frame : frames) {
      putU32(frame.first);
      putU32(frame.second);
    }
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> good =
      block({{n256::kStatic, 0x6u}, {n256::kDynamic, 0x80000000u}});
  crom.insert(crom.end(), good.begin(), good.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK_EQ(g_serumData.OriginalOnlySets(n256::kStatic), 0x6u);
    CHECK_EQ(g_serumData.OriginalOnlySets(n256::kDynamic), 0x80000000u);
    CHECK_EQ(g_serumData.OriginalOnlySets(n256::kBackground), 0u);
    Serum_Dispose();
  }
  CHECK(source::LoadCrom(s.Serialize(), n256::kBothPlanes) != NULL);
  CHECK(g_serumData.originalOnlySets.empty());
  Serum_Dispose();
  for (const auto& bad : {block({{n256::kStatic, 0u}}),
                          block({{n256::kDynamic, 1u}, {n256::kStatic, 1u}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// The frames of scenes a settings block lists are exactly the frames of
// scenes, each the frame of its step, found without generating a scene marker;
// a frame whose original is a marker but is not listed stays a game frame.
// Through a cROMc as well.
static void Test_CromSettingsSceneFrames(void) {
  n256::Synth s;
  {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << "7,2,100\n";
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(n256::kScene), 0, n256::kNPx);
    CHECK_EQ(generator.generateFrame(7, 1, s.Native(n256::kScene), 1, true),
             0xffff);
  }
  const auto block = [](std::vector<SerumSceneFrame> frames) {
    std::vector<uint8_t> payload;
    const auto put = [&payload](const void* data, size_t bytes) {
      const uint8_t* p = (const uint8_t*)data;
      payload.insert(payload.end(), p, p + bytes);
    };
    const uint32_t contents = kCromSettingsScenes | kCromSettingsSceneFrames;
    const uint32_t scenes = 1;
    const uint16_t scene[3] = {7, 2, 100};
    const uint8_t flags[7] = {0, 0, 0, 1, 0, 0, 0};
    put(&contents, 4);
    put(&scenes, 4);
    put(scene, sizeof(scene));
    put(flags, sizeof(flags));
    const uint32_t count = (uint32_t)frames.size();
    put(&count, 4);
    for (const SerumSceneFrame& frame : frames) {
      const uint8_t group[2] = {frame.group, 0};
      put(&frame.frameId, 4);
      put(&frame.sceneId, 2);
      put(&frame.frameIndex, 2);
      put(group, 2);
    }
    std::vector<uint8_t> result;
    const uint32_t magic = kCromSettingsMagic;
    const uint32_t size = (uint32_t)payload.size();
    result.insert(result.end(), (const uint8_t*)&magic,
                  (const uint8_t*)&magic + 4);
    result.insert(result.end(), (const uint8_t*)&size,
                  (const uint8_t*)&size + 4);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
  };
  const auto frameOfStep = [](uint8_t group, uint16_t index) {
    const auto it = g_serumData.sceneFrameIdByTriplet.find(
        MakeSceneTripletKey(7, group, index));
    return it == g_serumData.sceneFrameIdByTriplet.end() ? IDENTIFY_NO_FRAME
                                                         : it->second;
  };
  std::vector<uint8_t> crom = s.Serialize();
  const std::vector<uint8_t> listed =
      block({{n256::kStatic, 7, 1, 0}, {n256::kRotation, 7, 2, 1}});
  crom.insert(crom.end(), listed.begin(), listed.end());
  for (int viaConcentrate = 0; viaConcentrate < 2; ++viaConcentrate) {
    CHECK(settings::Load(crom, viaConcentrate != 0) != NULL);
    if (viaConcentrate) {
      Serum_Dispose();
      CHECK(Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                       n256::kBothPlanes) != NULL);
    }
    CHECK(g_serumData.sceneFramesFromColorization);
    CHECK_EQ(g_serumData.sceneFrames.size(), 2u);
    CHECK_EQ(g_serumData.frameIsScene.size(), n256::kFrameCount);
    if (g_serumData.frameIsScene.size() == n256::kFrameCount) {
      CHECK_EQ(g_serumData.frameIsScene[n256::kStatic], 1);
      CHECK_EQ(g_serumData.frameIsScene[n256::kRotation], 1);
      CHECK_EQ(g_serumData.frameIsScene[n256::kScene], 0);
    }
    CHECK_EQ(frameOfStep(1, 0), (uint32_t)n256::kStatic);
    CHECK_EQ(frameOfStep(2, 1), (uint32_t)n256::kRotation);
    CHECK_EQ(frameOfStep(1, 1), IDENTIFY_NO_FRAME);
    Serum_Dispose();
  }

  // An empty list: no frame of a scene, not even the one with the marker.
  std::vector<uint8_t> none = s.Serialize();
  const std::vector<uint8_t> empty = block({});
  none.insert(none.end(), empty.begin(), empty.end());
  CHECK(source::LoadCrom(none, n256::kBothPlanes) != NULL);
  CHECK(g_serumData.sceneFramesFromColorization);
  CHECK(std::none_of(g_serumData.frameIsScene.begin(),
                     g_serumData.frameIsScene.end(),
                     [](uint8_t isScene) { return isScene != 0; }));
  CHECK(g_serumData.sceneFrameIdByTriplet.empty());
  Serum_Dispose();

  // Without the list the marker makes the frame one, as before.
  std::vector<uint8_t> markers = s.Serialize();
  const std::vector<uint8_t> scenesOnly =
      settings::Block(kCromSettingsScenes, 0, 0);
  markers.insert(markers.end(), scenesOnly.begin(), scenesOnly.end());
  CHECK(source::LoadCrom(markers, n256::kBothPlanes) != NULL);
  CHECK(!g_serumData.sceneFramesFromColorization);
  if (g_serumData.frameIsScene.size() == n256::kFrameCount)
    CHECK_EQ(g_serumData.frameIsScene[n256::kScene], 1);
  Serum_Dispose();

  // A frame that does not exist, a list out of order and group 0 fail the
  // load.
  for (const auto& bad :
       {block({{n256::kFrameCount, 7, 1, 0}}),
        block({{n256::kRotation, 7, 1, 0}, {n256::kStatic, 7, 1, 1}}),
        block({{n256::kStatic, 7, 0, 0}})}) {
    std::vector<uint8_t> broken = s.Serialize();
    broken.insert(broken.end(), bad.begin(), bad.end());
    CHECK(source::LoadCrom(broken, n256::kBothPlanes) == NULL);
  }
  n256::Unload();
}

// The colorization of the cROM bytes, loaded through Serum_LoadFromSource()
// and through Serum_Load() on the cROMc Serum_ConcentrateFromSource() writes
// from the same source: the same loaded state and the same output.
static void ExpectConcentrateLoadsAsSource(const n256::Synth& s,
                                           const std::vector<uint8_t>& crom,
                                           const char* what) {
  const uint32_t framePixels = s.is256x64 ? n256::kNPx : n256::kOPx;
  Serum_SetMaximumUnknownFramesToSkip(0);
  Serum_SetIgnoreUnknownFramesTimeout(0);
  CHECK(source::LoadCrom(crom, n256::kBothPlanes) == &mySerum);
  const memload::Capture fromSource = memload::Run(s, framePixels);
  Serum_Dispose();
  const std::filesystem::path dir = n256::Dir() / "export";
  std::filesystem::remove_all(dir);
  CHECK(source::WriteCromc(crom, dir, n256::kRom));
  CHECK(Serum_Load(dir.string().c_str(), n256::kRom, n256::kBothPlanes) ==
        &mySerum);
  const memload::Capture fromCromc = memload::Run(s, framePixels);
  Serum_Dispose();
  if (fromSource.output.empty() || !(fromSource == fromCromc))
    Fail(__FILE__, __LINE__, "%s: the cROMc does not load as the source does",
         what);
}

// Serum_ConcentrateFromSource() writes the cROMc of the colorization
// Serum_LoadFromSource() builds: for 8- and 16-bit sprite IDs and with a
// settings block.
static void Test_SourceBuildsTheCromsColorization(void) {
  n256::Synth s;
  ExpectConcentrateLoadsAsSource(s, s.Serialize(), "format 0");
  ExpectConcentrateLoadsAsSource(memload::Plain128x32(),
                                 memload::Plain128x32().Serialize(),
                                 "format 0, 128x32");
  s.SetFormat(1, 40);
  std::vector<uint8_t> crom = s.Serialize();
  ExpectConcentrateLoadsAsSource(s, crom, "format 1, 40 slots");
  const std::vector<uint8_t> block = lights::Block();
  crom.insert(crom.end(), block.begin(), block.end());
  ExpectConcentrateLoadsAsSource(s, crom, "with a settings block");

  // No path, no cROMc.
  source::CromSource exported;
  exported.crom = crom;
  CHECK(exported.Parse());
  CHECK(!Serum_ConcentrateFromSource(&exported.source, ""));
  CHECK(!Serum_ConcentrateFromSource(&exported.source, NULL));
  CHECK(Serum_GetLastErrorMessage()[0] != '\0');

  // A source without fill() is refused.
  Serum_Colorization_Source empty{};
  CHECK(Serum_LoadFromSource(&empty, NULL, n256::kBothPlanes) == NULL);
  CHECK(Serum_LoadFromSource(NULL, NULL, n256::kBothPlanes) == NULL);
  CHECK(!Serum_ConcentrateFromSource(&empty, "x.cROMc"));
  n256::Unload();
}

// Serum_GetRomName() names the ROM the cROMc was made for, also when the file
// was loaded under another name, and "" once nothing is loaded.
static void Test_RomNameComesFromTheFile(void) {
  n256::Synth s;
  const std::filesystem::path dir = n256::Dir() / "rom_name";
  std::filesystem::remove_all(dir);
  CHECK(source::WriteCromc(s.Serialize(), dir, n256::kRom));
  CHECK(Serum_GetRomName()[0] == '\0');
  std::filesystem::create_directories(dir / "serum");
  std::filesystem::rename(
      dir / n256::kRom / (std::string(n256::kRom) + ".cROMc"),
      dir / "serum" / "serum.cROMc");
  CHECK(Serum_Load(dir.string().c_str(), "serum", n256::kBothPlanes) ==
        &mySerum);
  CHECK(strcmp(Serum_GetRomName(), n256::kRom) == 0);
  Serum_Dispose();
  CHECK(Serum_GetRomName()[0] == '\0');
  n256::Unload();
}

// Serum_LoadFromSource() with a pup.csv: its scenes, parsed before the lookups
// are built, give the state and output of Serum_Load() of a cROMc that carries
// them; without a path there are no scenes.
static void Test_SourceLoadWithScenes(void) {
  const char* const csv = "7,2,100\n";
  n256::Synth s;
  {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "scene.csv").string();
    {
      std::ofstream out(path);
      out << csv;
    }
    SceneGenerator generator;
    CHECK(generator.parseCSV(path));
    generator.setDepth(2);
    memset(s.Native(n256::kScene), 0, n256::kNPx);
    CHECK_EQ(generator.generateFrame(7, 1, s.Native(n256::kScene), 1, true),
             0xffff);
  }
  const uint32_t framePixels = s.is256x64 ? n256::kNPx : n256::kOPx;
  const std::vector<uint8_t> crom = s.Serialize();
  if (!n256::Load(s, n256::kBothPlanes, true, csv)) return;
  CHECK(g_serumData.sceneGenerator->isActive());
  const memload::Capture fromFile = memload::Run(s, framePixels);
  Serum_Dispose();

  // The colorization from the source, with the pup.csv.
  const std::string csvPath =
      (n256::Dir() / n256::kRom / (std::string(n256::kRom) + ".pup.csv"))
          .string();
  {
    std::ofstream out(csvPath);
    out << csv;
  }
  Serum_SetMaximumUnknownFramesToSkip(0);
  Serum_SetIgnoreUnknownFramesTimeout(0);
  CHECK(source::LoadCrom(crom, n256::kBothPlanes, csvPath.c_str()) == &mySerum);
  lastTriggerID = 0xffffffff;
  CHECK(g_serumData.sceneGenerator->isActive());
  CHECK_EQ(g_serumData.frameIsScene.size(), n256::kFrameCount);
  if (g_serumData.frameIsScene.size() == n256::kFrameCount)
    CHECK_EQ(g_serumData.frameIsScene[n256::kScene], 1);
  CHECK(memload::Run(s, framePixels) == fromFile);
  Serum_Dispose();

  // No path: no scenes.
  CHECK(source::LoadCrom(crom, n256::kBothPlanes) == &mySerum);
  CHECK(!g_serumData.sceneGenerator->isActive());
  n256::Unload();
}

// A source has no directory: nothing is written, whatever the cROMc setting.
static void Test_SourceLoadWritesNoFile(void) {
  const n256::Synth s;
  const std::vector<uint8_t> crom = s.Serialize();
  const std::filesystem::path dir = n256::Dir();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::filesystem::path before = std::filesystem::current_path();
  std::filesystem::current_path(dir);
  CHECK(source::LoadCrom(crom, n256::kBothPlanes) != NULL);
  CHECK(std::filesystem::is_empty(dir));
  std::filesystem::current_path(before);
  n256::Unload();
}

static void Test_SourceLoadFailuresAreClean(void) {
  const n256::Synth s;
  const std::vector<uint8_t> crom = s.Serialize();
  const auto expectNothingLoaded = [](void) {
    CHECK(!cromloaded);
    CHECK(!g_serumData.is256x64);
    CHECK(mySerum.frame32 == NULL);
    CHECK(mySerum.frame64 == NULL);
    CHECK(framechecked == NULL);
    CHECK(Serum_GetLastErrorMessage()[0] != '\0');
  };

  // A failed call also releases what was loaded before it.
  CHECK(source::LoadCrom(crom, n256::kBothPlanes) != NULL);
  CHECK(Serum_LoadFromSource(NULL, NULL, n256::kBothPlanes) == NULL);
  expectNothingLoaded();

  // A geometry the loader refuses, and header values it cannot use.
  const auto expectFailure = [&](void (*change)(source::CromSource&)) {
    CHECK(source::LoadCrom(crom, n256::kBothPlanes) != NULL);
    source::CromSource bad;
    bad.crom = crom;
    CHECK(bad.Parse());
    change(bad);
    CHECK(Serum_LoadFromSource(&bad.source, NULL, n256::kBothPlanes) == NULL);
    expectNothingLoaded();
  };
  expectFailure([](source::CromSource& bad) { bad.source.width = 192; });
  expectFailure([](source::CromSource& bad) { bad.source.frames = 0; });
  expectFailure([](source::CromSource& bad) { bad.source.colors = 0; });
  expectFailure(
      [](source::CromSource& bad) { bad.source.spritesPerFrame = 0; });
  expectFailure([](source::CromSource& bad) {
    bad.source.spritesPerFrame = MAX_SPRITES_PER_FRAME + 1;
  });

  // The next valid load is not affected by any of it.
  CHECK(source::LoadCrom(crom, FLAG_REQUEST_64P_FRAMES) != NULL);
  CHECK(g_serumData.is256x64);
  n256::Colorize(s.Frame(n256::kStatic));
  CHECK_EQ(mySerum.frameID, n256::kStatic);
  EXPECT_ONLY_PLANE64();
  EXPECT_PLANE64([](uint32_t x, uint32_t y) {
    return n256::C64(n256::kStatic, y * n256::kNW + x);
  });
  n256::Unload();
}

// Serum_Load() loads a cROMc only. A cROM or a cRZ where the cROMc would be is
// not loaded, and the log names it.
namespace rawfile {

static std::vector<std::string> g_log;

static void SERUM_CALLBACK Collect(const char* format, va_list args,
                                   const void* userData) {
  (void)userData;
  char line[1024];
  vsnprintf(line, sizeof(line), format, args);
  g_log.push_back(line);
}

}  // namespace rawfile

static void Test_LoadRefusesRawFiles(void) {
  const n256::Synth s;
  for (const char* extension : {".cROM", ".cRZ"}) {
    const std::filesystem::path dir = n256::Dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / n256::kRom);
    const std::string name = std::string(n256::kRom) + extension;
    WriteTestFile(dir / n256::kRom / name, s.Serialize());
    rawfile::g_log.clear();
    Serum_SetLogCallback(rawfile::Collect, NULL);
    CHECK(Serum_Load(dir.string().c_str(), n256::kRom, n256::kBothPlanes) ==
          NULL);
    Serum_SetLogCallback(NULL, NULL);
    CHECK(!cromloaded);
    bool named = false;
    for (const std::string& line : rawfile::g_log)
      named = named || (line.find(name) != std::string::npos &&
                        line.find("not loaded") != std::string::npos);
    CHECK(named);
    // Nothing was written in its place.
    CHECK(!std::filesystem::exists(dir / n256::kRom /
                                   (std::string(n256::kRom) + ".cROMc")));
  }
  n256::Unload();
}

// ---------------------------------------------------------------------------

struct TestCase {
  const char* name;
  void (*fn)(void);
};

// ---- Signed colorizations

namespace signing {

static std::vector<uint8_t> Hex(const char* text) {
  std::vector<uint8_t> out;
  for (; text[0] && text[1]; text += 2) {
    unsigned value = 0;
    sscanf(text, "%2x", &value);
    out.push_back((uint8_t)value);
  }
  return out;
}

static serum_signing::Seed SeedOf(uint8_t fill) {
  serum_signing::Seed seed;
  for (size_t i = 0; i < seed.size(); ++i) seed[i] = (uint8_t)(fill + i * 7);
  return seed;
}

// A root key for the tests, trusted in place of the built-in ones while the
// scope lives, and an author certified by it through an issuer.
struct TestKeys {
  serum_signing::Seed root = SeedOf(1), issuer = SeedOf(2), author = SeedOf(3);
  std::string certificate;
  TestKeys() {
    serum_signing::SetRootPublicKeysForTesting(
        {serum_signing::PublicKeyFromSeed(root)});
    const auto issuerCertificate =
        serum_signing::Certify(serum_signing::CertificateRole::Issuer,
                               serum_signing::PublicKeyFromSeed(issuer), 1,
                               "test:issuer", "Test issuer", root);
    const auto authorCertificate =
        serum_signing::Certify(serum_signing::CertificateRole::Author,
                               serum_signing::PublicKeyFromSeed(author), 2,
                               "github:42", "author42", issuer);
    certificate = serum_signing::ChainToText(
        serum_signing::SerializeChain({authorCertificate, issuerCertificate}));
  }
  ~TestKeys() { serum_signing::SetRootPublicKeysForTesting({}); }
  Serum_Signing_Key Key() const { return {author.data(), certificate.c_str()}; }
};

static std::filesystem::path CromcPath() {
  return n256::Dir() / n256::kRom / (std::string(n256::kRom) + ".cROMc");
}

// Writes the cROMc of the cROM, signed with the key unless it is NULL.
static bool Write(const std::vector<uint8_t>& crom,
                  const Serum_Signing_Key* key) {
  std::error_code ec;
  std::filesystem::remove_all(n256::Dir(), ec);
  std::filesystem::create_directories(n256::Dir() / n256::kRom);
  source::CromSource source;
  source.crom = crom;
  if (!source.Parse()) return false;
  return Serum_ConcentrateFromSourceSigned(&source.source,
                                           CromcPath().string().c_str(), key);
}

static uint32_t Status(void) {
  Serum_Authenticity authenticity{};
  authenticity.size = sizeof(authenticity);
  if (!Serum_GetAuthenticity(&authenticity)) return 0xffffffffu;
  return authenticity.status;
}

static uint32_t FileStatus(void) {
  Serum_Authenticity authenticity{};
  authenticity.size = sizeof(authenticity);
  if (!Serum_CheckConcentrateSignature(CromcPath().string().c_str(),
                                       &authenticity))
    return 0xffffffffu;
  return authenticity.status;
}

// Changes a byte of the signature itself: the colorization still loads, and
// no longer matches its signature.
static void DamageSignature(void) {
  std::fstream file(CromcPath(),
                    std::ios::in | std::ios::out | std::ios::binary);
  file.seekg(-20, std::ios::end);
  char c = 0;
  file.read(&c, 1);
  c ^= 0x10;
  file.seekp(-20, std::ios::end);
  file.write(&c, 1);
}

// The cROM with a settings block that makes the frame the notice frame.
static std::vector<uint8_t> WithNoticeFrame(const n256::Synth& s,
                                            uint32_t frameId) {
  std::vector<uint8_t> payload;
  const auto put = [&payload](const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    payload.insert(payload.end(), p, p + bytes);
  };
  const uint32_t contents = kCromSettingsNoticeFrame;
  put(&contents, 4);
  put(&frameId, 4);
  put(s.Native(frameId), n256::kNPx);
  std::vector<uint8_t> crom = s.Serialize();
  const uint32_t magic = kCromSettingsMagic;
  const uint32_t size = (uint32_t)payload.size();
  crom.insert(crom.end(), (const uint8_t*)&magic, (const uint8_t*)&magic + 4);
  crom.insert(crom.end(), (const uint8_t*)&size, (const uint8_t*)&size + 4);
  crom.insert(crom.end(), payload.begin(), payload.end());
  return crom;
}

static Serum_Frame_Struc* Load(void) {
  Serum_SetMaximumUnknownFramesToSkip(0);
  Serum_SetIgnoreUnknownFramesTimeout(0);
  return Serum_Load(n256::Dir().string().c_str(), n256::kRom,
                    n256::kBothPlanes);
}

static uint32_t Colorize(const n256::Synth& s, uint32_t frameId) {
  std::vector<uint8_t> frame = s.Frame(frameId);
  return Serum_Colorize(frame.data());
}

// The pixels of the notice text's band in the 256x64 plane that are not
// black.
static uint32_t LitBandPixels(void) {
  uint32_t lit = 0;
  for (uint32_t y = 23; y < 41; ++y)
    for (uint32_t x = 0; x < 256; ++x)
      if (mySerum.frame64[y * 256 + x] != 0) ++lit;
  return lit;
}

}  // namespace signing

// SHA-512 and Ed25519 give the values of FIPS 180-4 and RFC 8032.
static void Test_SigningPrimitives(void) {
  const serum_signing::Digest abc = serum_signing::Sha512Of("abc", 3);
  CHECK(std::vector<uint8_t>(abc.begin(), abc.end()) ==
        signing::Hex("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee6"
                     "4b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e"
                     "2a9ac94fa54ca49f"));
  const std::vector<uint8_t> seedBytes = signing::Hex(
      "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb");
  serum_signing::Seed seed;
  std::copy(seedBytes.begin(), seedBytes.end(), seed.begin());
  const serum_signing::PublicKey key = serum_signing::PublicKeyFromSeed(seed);
  CHECK(std::vector<uint8_t>(key.begin(), key.end()) ==
        signing::Hex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f1"
                     "2af4660c"));
  const uint8_t message = 0x72;
  serum_signing::Signature signature = serum_signing::Sign(seed, &message, 1);
  CHECK(std::vector<uint8_t>(signature.begin(), signature.end()) ==
        signing::Hex("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223"
                     "ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aee"
                     "b00d291612bb0c00"));
  CHECK(serum_signing::Verify(key, &message, 1, signature));
  const uint8_t other = 0x73;
  CHECK(!serum_signing::Verify(key, &other, 1, signature));
  signature[40] ^= 1;
  CHECK(!serum_signing::Verify(key, &message, 1, signature));
}

// A certificate chain leads to a trusted root key through an issuer, or
// directly; one a stranger signed, or that was changed, does not. Its text
// form reads back.
static void Test_SigningCertificates(void) {
  const signing::TestKeys keys;
  std::vector<uint8_t> bytes;
  CHECK(serum_signing::ChainFromText(keys.certificate, bytes));
  std::vector<serum_signing::Certificate> chain;
  CHECK(serum_signing::ParseChain(bytes.data(), bytes.size(), chain));
  CHECK_EQ(chain.size(), 2u);
  CHECK(chain[0].identity == "github:42" && chain[0].name == "author42");
  std::string reason;
  CHECK(serum_signing::CheckChain(chain, reason));

  const auto direct =
      serum_signing::Certify(serum_signing::CertificateRole::Author,
                             serum_signing::PublicKeyFromSeed(keys.author), 3,
                             "github:43", "x", keys.root);
  CHECK(serum_signing::CheckChain({direct}, reason));

  const auto stranger =
      serum_signing::Certify(serum_signing::CertificateRole::Author,
                             serum_signing::PublicKeyFromSeed(keys.author), 3,
                             "github:44", "y", signing::SeedOf(9));
  CHECK(!serum_signing::CheckChain({stranger}, reason));

  // An author certificate cannot certify another author.
  const auto byAuthor = serum_signing::Certify(
      serum_signing::CertificateRole::Author,
      serum_signing::PublicKeyFromSeed(signing::SeedOf(9)), 3, "github:45", "z",
      keys.author);
  CHECK(!serum_signing::CheckChain({byAuthor, chain[0]}, reason));

  std::vector<serum_signing::Certificate> renamed = chain;
  renamed[0].name = "someone else";
  CHECK(!serum_signing::CheckChain(renamed, reason));

  Serum_Authenticity authenticity{};
  authenticity.size = sizeof(authenticity);
  const serum_signing::PublicKey authorKey =
      serum_signing::PublicKeyFromSeed(keys.author);
  CHECK(Serum_Signing_CheckCertificate(keys.certificate.c_str(),
                                       authorKey.data(), &authenticity));
  CHECK(std::string(authenticity.name) == "author42");
  const serum_signing::PublicKey otherKey =
      serum_signing::PublicKeyFromSeed(signing::SeedOf(9));
  CHECK(!Serum_Signing_CheckCertificate(keys.certificate.c_str(),
                                        otherKey.data(), &authenticity));
  CHECK(!Serum_Signing_CheckCertificate("SERUM-CERTIFICATE-1:AAAA", NULL,
                                        &authenticity));
}

// A signed cROMc loads as before and says who signed it; a changed signature
// makes it modified; an unsigned one is unsigned. A certificate for another
// key signs nothing.
static void Test_SigningCromc(void) {
  const signing::TestKeys keys;
  n256::Synth s;
  const Serum_Signing_Key key = keys.Key();
  CHECK(signing::Write(s.Serialize(), &key));
  CHECK_EQ(signing::FileStatus(), (uint32_t)SERUM_AUTHENTICITY_SIGNED);
  CHECK(signing::Load() != NULL);
  CHECK_EQ(signing::Status(), (uint32_t)SERUM_AUTHENTICITY_SIGNED);
  Serum_Authenticity authenticity{};
  authenticity.size = sizeof(authenticity);
  CHECK(Serum_GetAuthenticity(&authenticity));
  CHECK(std::string(authenticity.identity) == "github:42");
  signing::Colorize(s, n256::kStatic);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
  Serum_Dispose();
  CHECK_EQ(signing::Status(), (uint32_t)SERUM_AUTHENTICITY_UNSIGNED);

  signing::DamageSignature();
  CHECK_EQ(signing::FileStatus(), (uint32_t)SERUM_AUTHENTICITY_MODIFIED);
  CHECK(signing::Load() != NULL);
  CHECK_EQ(signing::Status(), (uint32_t)SERUM_AUTHENTICITY_MODIFIED);
  Serum_Dispose();

  CHECK(signing::Write(s.Serialize(), NULL));
  CHECK_EQ(signing::FileStatus(), (uint32_t)SERUM_AUTHENTICITY_UNSIGNED);
  CHECK(signing::Load() != NULL);
  CHECK_EQ(signing::Status(), (uint32_t)SERUM_AUTHENTICITY_UNSIGNED);
  Serum_Dispose();

  const serum_signing::Seed other = signing::SeedOf(9);
  const Serum_Signing_Key wrong{other.data(), keys.certificate.c_str()};
  CHECK(!signing::Write(s.Serialize(), &wrong));

  // Without the trusted root key the same signature vouches for nothing.
  CHECK(signing::Write(s.Serialize(), &key));
  serum_signing::SetRootPublicKeysForTesting({other});
  CHECK_EQ(signing::FileStatus(), (uint32_t)SERUM_AUTHENTICITY_MODIFIED);
  n256::Unload();
}

// The signature covers the content in chunks of a MiB: the digest is the
// SHA-512 of the chunk size, the length and the chunks' SHA-512, whether the
// file is read or the digests are given. A byte changed in any chunk, a
// digest that does not match and a block of the first version make the file
// modified.
static void Test_SigningChunkedContent(void) {
  const signing::TestKeys keys;
  CHECK_EQ(serum_signing::ContentChunks(0), 0u);
  CHECK_EQ(serum_signing::ContentChunks(1), 1u);
  CHECK_EQ(serum_signing::ContentChunks(1u << 20), 1u);
  CHECK_EQ(serum_signing::ContentChunks((1u << 20) + 1), 2u);

  std::vector<uint8_t> content((5u << 19) + 17);
  for (size_t i = 0; i < content.size(); ++i)
    content[i] = (uint8_t)(i * 131 + (i >> 11));
  std::vector<serum_signing::Digest> chunks;
  for (size_t at = 0; at < content.size(); at += 1u << 20)
    chunks.push_back(serum_signing::Sha512Of(
        content.data() + at, std::min<size_t>(1u << 20, content.size() - at)));
  CHECK_EQ(chunks.size(), 3u);
  std::vector<uint8_t> layout = {0x00, 0x00, 0x10, 0x00};
  for (int i = 0; i < 8; ++i)
    layout.push_back((uint8_t)((uint64_t)content.size() >> (8 * i)));
  for (const auto& chunk : chunks)
    layout.insert(layout.end(), chunk.begin(), chunk.end());
  const serum_signing::Digest digest =
      serum_signing::ContentDigestOf(content.data(), content.size());
  CHECK(digest == serum_signing::Sha512Of(layout.data(), layout.size()));
  CHECK(digest == serum_signing::ContentDigest(chunks, content.size()));
  CHECK(digest != serum_signing::Sha512Of(content.data(), content.size()));
  const serum_signing::Digest empty = serum_signing::ContentDigestOf(NULL, 0);
  std::vector<uint8_t> emptyLayout = {0x00, 0x00, 0x10, 0x00};
  emptyLayout.resize(12, 0);
  CHECK(empty == serum_signing::Sha512Of(emptyLayout.data(), 12));

  std::vector<uint8_t> chain;
  CHECK(serum_signing::ChainFromText(keys.certificate, chain));
  const std::vector<uint8_t> trailer =
      serum_signing::BuildTrailer(digest, chain, keys.author);
  std::error_code ec;
  std::filesystem::create_directories(n256::Dir(), ec);
  const std::filesystem::path path = n256::Dir() / "chunks.cROMc";
  const auto write = [&](const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write((const char*)bytes.data(), (std::streamsize)bytes.size());
  };
  const auto status = [&](const std::vector<serum_signing::Digest>* given) {
    return serum_signing::CheckFile(path.string().c_str(), given).authenticity;
  };
  std::vector<uint8_t> file = content;
  file.insert(file.end(), trailer.begin(), trailer.end());
  write(file);
  CHECK(status(NULL) == serum_signing::Authenticity::Signed);
  CHECK(status(&chunks) == serum_signing::Authenticity::Signed);
  CHECK_EQ(serum_signing::CheckFile(path.string().c_str()).contentBytes,
           (uint64_t)content.size());
  // Digests of another number of chunks are not used: the file is read.
  const std::vector<serum_signing::Digest> tooFew(chunks.begin(),
                                                  chunks.begin() + 2);
  CHECK(status(&tooFew) == serum_signing::Authenticity::Signed);
  // Digests of the right number are used as they are.
  std::vector<serum_signing::Digest> wrong = chunks;
  wrong[1][0] ^= 1;
  CHECK(status(&wrong) == serum_signing::Authenticity::Modified);

  for (const size_t at : {(size_t)0, (size_t)(1u << 20) - 1,
                          (size_t)(1u << 20) + 5, content.size() - 1}) {
    std::vector<uint8_t> changed = file;
    changed[at] ^= 0x40;
    write(changed);
    CHECK(status(NULL) == serum_signing::Authenticity::Modified);
  }

  // A block of the first version, whose signature covered the SHA-512 of the
  // whole content, is not read.
  std::vector<uint8_t> first = file;
  first[content.size() + 4] = 1;
  write(first);
  CHECK(status(NULL) == serum_signing::Authenticity::Modified);
  std::filesystem::remove(path, ec);
}

// The notice frame is never identified. In a modified colorization it is shown
// in place of the frames that come for the first seconds, then the frames are
// identified as before, the frame shown before the notice too; a reminder
// follows minutes later.
static void Test_SigningNoticeFrame(void) {
  const signing::TestKeys keys;
  n256::Synth s;
  const std::vector<uint8_t> crom =
      signing::WithNoticeFrame(s, n256::kRotation);
  const Serum_Signing_Key key = keys.Key();

  CHECK(signing::Write(crom, &key));
  CHECK(signing::Load() != NULL);
  CHECK_EQ(g_serumData.noticeFrameId, (uint32_t)n256::kRotation);
  signing::Colorize(s, n256::kRotation);
  CHECK(mySerum.frameID != (uint32_t)n256::kRotation);
  signing::Colorize(s, n256::kStatic);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
  Serum_Dispose();

  signing::DamageSignature();
  CHECK(signing::Load() != NULL);
  CHECK(signing::Colorize(s, n256::kStatic) != IDENTIFY_NO_FRAME);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kRotation);
  CHECK(g_notice.showing);
  // It stays while frames come.
  CHECK_EQ(signing::Colorize(s, n256::kDynamic), IDENTIFY_SAME_FRAME);
  // Its time is up: the next frame is identified, as the frame before the
  // notice is.
  g_notice.untilMs = GetMonotonicTimeMs() - 1;
  CHECK(signing::Colorize(s, n256::kStatic) != IDENTIFY_SAME_FRAME);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
  CHECK(!g_notice.showing);
  const uint32_t gap = g_notice.nextAtMs - GetMonotonicTimeMs();
  CHECK(gap >= kNoticeReminderMinGapMs - 1000 &&
        gap <= kNoticeReminderMaxGapMs);
  g_notice.nextAtMs = GetMonotonicTimeMs() - 1;
  signing::Colorize(s, n256::kDynamic);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kRotation);
  CHECK(g_notice.untilMs - GetMonotonicTimeMs() <= kNoticeReminderMs);
  Serum_Dispose();

  // Signed and unchanged: no notice.
  CHECK(signing::Write(crom, &key));
  CHECK(signing::Load() != NULL);
  signing::Colorize(s, n256::kStatic);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
  CHECK(!g_notice.showing);
  n256::Unload();
}

// A modified colorization without a notice frame is colorized with the words
// over it for the first seconds.
static void Test_SigningNoticeText(void) {
  const signing::TestKeys keys;
  n256::Synth s;
  const Serum_Signing_Key key = keys.Key();
  CHECK(signing::Write(s.Serialize(), &key));
  signing::DamageSignature();
  CHECK(signing::Load() != NULL);
  signing::Colorize(s, n256::kStatic);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
  CHECK(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK);
  const uint32_t lit = signing::LitBandPixels();
  CHECK(lit > 100 && lit < 256 * 18 / 2);
  for (uint32_t x = 0; x < 256; ++x) CHECK_EQ(mySerum.frame64[23 * 256 + x], 0);
  CHECK(mySerum.frame64[10 * 256 + 10] != 0 ||
        mySerum.frame64[50 * 256 + 50] != 0);
  g_notice.untilMs = GetMonotonicTimeMs() - 1;
  signing::Colorize(s, n256::kStatic);
  CHECK_EQ(mySerum.frameID, (uint32_t)n256::kStatic);
  CHECK(mySerum.frame64[23 * 256 + 5] != 0);
  n256::Unload();
}

// The delays Serum_Load() asked for since the test began (WaitMs() is
// replaced in main()).
static std::vector<uint32_t> g_loadDelays;
static void RecordLoadDelay(uint32_t ms) { g_loadDelays.push_back(ms); }

// A cROMc of the current version without a signature loads late; a signed
// one, a modified one and a cROMc of libserum 2.8.2 (version 9) do not.
static void Test_UnsignedLoadDelay(void) {
  const signing::TestKeys keys;
  n256::Synth s;
  // As libserum is built by default; a build may set another delay.
  struct DelayScope {
    const uint32_t saved = g_unsignedLoadDelayMs;
    DelayScope() { g_unsignedLoadDelayMs = 30000; }
    ~DelayScope() { g_unsignedLoadDelayMs = saved; }
  } delay;
  g_loadDelays.clear();
  CHECK(signing::Write(s.Serialize(), NULL));
  CHECK(signing::Load() != NULL);
  CHECK(g_loadDelays == std::vector<uint32_t>{30000});

  const std::string cromc = signing::CromcPath().string();
  g_serumData.concentrateFileVersion = 9;
  CHECK(g_serumData.SaveToFile(cromc.c_str()));
  Serum_Dispose();
  g_loadDelays.clear();
  CHECK(signing::Load() != NULL);
  CHECK_EQ(g_serumData.concentrateFileVersion, 9);
  CHECK(g_loadDelays.empty());
  Serum_Dispose();

  const Serum_Signing_Key key = keys.Key();
  CHECK(signing::Write(s.Serialize(), &key));
  CHECK(signing::Load() != NULL);
  signing::DamageSignature();
  Serum_Dispose();
  CHECK(signing::Load() != NULL);
  CHECK(g_loadDelays.empty());
  n256::Unload();
}

// The colorization's text from the settings block is in the cROMc header as
// it is, right after the version, and comes back with the load.
static void Test_ColorizationText(void) {
  n256::Synth s;
  const std::string text =
      "Serum colorization of n256tst\nAuthor: Someone\nLicense: CC BY-ND "
      "4.0\n";
  std::vector<uint8_t> payload;
  const auto put = [&payload](const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    payload.insert(payload.end(), p, p + bytes);
  };
  const uint32_t contents = kCromSettingsColorizationText;
  const uint32_t length = (uint32_t)text.size();
  put(&contents, 4);
  put(&length, 4);
  put(text.data(), text.size());
  std::vector<uint8_t> crom = s.Serialize();
  const uint32_t magic = kCromSettingsMagic;
  const uint32_t size = (uint32_t)payload.size();
  crom.insert(crom.end(), (const uint8_t*)&magic, (const uint8_t*)&magic + 4);
  crom.insert(crom.end(), (const uint8_t*)&size, (const uint8_t*)&size + 4);
  crom.insert(crom.end(), payload.begin(), payload.end());

  CHECK(signing::Write(crom, NULL));
  std::ifstream in(signing::CromcPath(), std::ios::binary);
  std::vector<char> head(10 + text.size());
  in.read(head.data(), (std::streamsize)head.size());
  CHECK(std::string(head.data(), 4) == "CROM");
  CHECK(std::string(head.data() + 10, text.size()) == text);
  CHECK(signing::Load() != NULL);
  CHECK(std::string(Serum_GetColorizationText()) == text);
  Serum_Dispose();
  CHECK(std::string(Serum_GetColorizationText()).empty());
  n256::Unload();
}

// The development versions between libserum 2.8.2's cROMc (version 9) and the
// current one are not read.
static void Test_DevelopmentVersionsRefused(void) {
  n256::Synth s;
  CHECK(signing::Write(s.Serialize(), NULL));
  CHECK(signing::Load() != NULL);
  Serum_Dispose();
  for (uint16_t version : {10, 18, SERUM_CONCENTRATE_VERSION - 1}) {
    std::fstream file(signing::CromcPath(),
                      std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(4);
    file.write((const char*)&version, 2);
    file.close();
    CHECK(signing::Load() == NULL);
  }
  n256::Unload();
}

static const TestCase kTests[] = {
    {"preserve/thin_arm_under_lit_band", Test_ThinArmUnderLitBandIsKept},
    {"preserve/lit_band_scales_as_artwork", Test_LitBandStillScalesAsArtwork},
    {"preserve/solid_corner_rounds", Test_SolidCornerIsRounded},
    {"preserve/corner_needs_both_orthogonals",
     Test_CornerNeedsBothOrthogonalsBehind},
    {"preserve/rounds_on_black_background",
     Test_PreserveStillRoundsOnBlackBackground},
    {"upscale/every_pixel_written", Test_EveryDestinationPixelIsWritten},
    {"upscale/line_doubling_replicates", Test_LineDoublingReplicates},
    {"upscale/no_yield_to_hd_nothing", Test_LayerDoesNotYieldToHdNothing},
    {"upscale/sprite_region_not_left_stale", Test_SpriteRegionIsNotLeftStale},
    {"upscale/sprite_region_restores_background_fill",
     Test_SpriteRegionRestoresBackgroundFill},
    {"shadow/every_dyna_layer", Test_EveryDynaLayerCastsItsShadow},
    {"shadow/claim_marker_is_not_a_layer", Test_ShadowClaimMarkerIsNotALayer},
    {"shadow/offset_modes", Test_ShadowOffsetModes},
    {"shadow/never_covers_lit_content", Test_ShadowNeverCoversLitContent},
    {"shadow/deferred_leaves_plane_alone",
     Test_DeferredShadowLeavesThePlaneAlone},
    {"shadow/replay_yields_to_lit_content",
     Test_ReplayedShadowYieldsToLitContent},
    {"rotation/no_rotation_writes_both_halves",
     Test_NoRotationWritesBothHalves},
    {"hash/frame_dword_slot_uses_high_bits", Test_FrameDwordSlotUsesHighBits},
    {"separator/not_fused_with_digit", Test_SeparatorIsNotFusedWithTheDigit},
    {"separator/survives_a_row_wipe", Test_SeparatorSurvivesARowWipe},
    {"separator/judged_in_its_own_line",
     Test_SeparatorsAreJudgedInTheirOwnLine},
    {"separator/survives_an_interruption",
     Test_SeparatorSurvivesAnInterruption},
    {"separator/envelope_follows_the_font",
     Test_SeparatorEnvelopeFollowsTheFont},
    {"separator/identical_treated_alike",
     Test_IdenticalSeparatorsAreTreatedAlike},
    {"separator/stern_score_column",
     Test_SternStyleScoreColumnKeepsEverySeparator},
    {"separator/two_lines_keep_separators",
     Test_TwoLinesOfScoresKeepTheirSeparators},
    {"separator/full_height_rule_ignored",
     Test_AFullHeightRuleDoesNotDisturbTheText},
    {"separator/scaled_as_its_own_shape", Test_SeparatorIsScaledAsItsOwnShape},
    {"separator/touching_a_digit_is_not_grown",
     Test_SeparatorTouchingADigitIsNotGrown},
    {"separator/still_casts_a_shadow", Test_SeparatorStillCastsAShadow},
    {"colorize/static_content", Test_StaticContentIsTakenFromTheFrame},
    {"colorize/unchanged_picture_keeps_extra_plane",
     Test_UnchangedPictureKeepsItsExtraPlane},
    {"colorize/hd_sprite_art_blocks_reuse", Test_HdSpriteArtBlocksReuse},
    {"colorize/hd_static_frame_is_not_reused", Test_HdStaticFrameIsNotReused},
    {"colorize/original_only_set_shows_the_extra_plane",
     Test_OriginalOnlySetShowsTheExtraPlane},
    {"colorize/finished_frame_already_on_display",
     Test_FinishedFrameAlreadyOnDisplay},
    {"colorize/background_mask", Test_BackgroundShowsThroughItsMask},
    {"colorize/dynamic_zone_colours", Test_DynamicZoneColoursComeFromItsSet},
    {"colorize/dynamic_zone_active_mask",
     Test_DynamicZoneOnlyAppliesWhereActive},
    {"colorize/unlit_dynamic_colour_on_request",
     Test_UnlitDynamicColourBeatsTheBackgroundOnRequest},
    {"colorize/unlit_dynamic_colour_casts_shadow",
     Test_UnlitDynamicColourCastsItsShadow},
    {"sidecar/matches_libframeutil", Test_AlgorithmMatchesLibframeutil},
    {"sparse/round_trip", Test_SparseVectorRoundTrip},
    {"sparse/drops_empty_payloads", Test_SparseVectorDropsEmptyPayloads},
    {"sparse/parent_gating", Test_SparseVectorParentGating},
    {"sparse/value_packing_is_exact", Test_SparseVectorValuePackingIsExact},
    {"sparse/wide_values_round_trip", Test_SparseVectorWideValuesRoundTrip},
    {"sparse/differences_read_back_the_values",
     Test_SparseVectorDifferencesReadBackTheValues},
    {"sparse/differences_keep_shared_payloads",
     Test_SparseVectorDifferencesKeepSharedPayloads},
    {"sparse/difference_bases_without_cycles",
     Test_SparseVectorDifferenceBasesWithoutCycles},
    {"rotation/advances_tagged_pixels_only",
     Test_RotationAdvancesTaggedPixelsOnly},
    {"rotation/wraps_at_length", Test_RotationWrapsAtItsLength},
    {"rotation/empty_slot_not_due_next", Test_EmptyRotationSlotIsNotDueNext},
    {"rotation/dynamic_content_and_shadow_32p",
     Test_DynamicContentAndItsShadowDoNotRotate32},
    {"rotation/dynamic_content_and_shadow_64p",
     Test_DynamicContentAndItsShadowDoNotRotate64},
    {"rotation/dynamic_content_and_shadow_both",
     Test_DynamicContentAndItsShadowDoNotRotateBoth},
    {"n256/loads_and_forgets", Test_N256LoadsAndForgets},
    {"n256/rejects_other_geometry", Test_N256RejectsOtherGeometry},
    {"n256/identification", Test_N256Identification},
    {"n256/static_content", Test_N256StaticContent},
    {"n256/dynamic_content", Test_N256DynamicContent},
    {"n256/background_over_black", Test_N256BackgroundOverBlack},
    {"n256/sprite_detection", Test_N256SpriteDetection},
    {"n256/same_sprite_in_two_slots", Test_SameSpriteInTwoSlots},
    {"crom/format_1_sprites", Test_CromFormat1Sprites},
    {"cromc/scene_frames_as_differences",
     Test_ConcentrateStoresSceneFramesAsDifferences},
    {"cromc/version_9_sprites", Test_ConcentrateVersion9Sprites},
    {"n256/sprite_drawing", Test_N256SpriteDrawing},
    {"n256/rotation", Test_N256Rotation},
    {"n256/request_both", Test_N256RequestBoth},
    {"n256/request_32p_only", Test_N256Request32pOnly},
    {"n256/request_fallback", Test_N256RequestFallback},
    {"n256/unknown_frame_fallback", Test_N256UnknownFrameFallback},
    {"n256/monochrome_palette", Test_N256MonochromePalette},
    {"n256/without_extra_data", Test_N256WithoutExtraData},
    {"n256/black_frame_is_judged_whole", Test_N256BlackFrameIsJudgedWhole},
    {"n256/scene_lookup", Test_N256SceneLookup},
    {"n256/scene_search_by_mask_and_shape", Test_N256SceneSearchByMaskAndShape},
    {"n256/flag_off_is_unchanged", Test_N256FlagOffIsUnchanged},
    {"sprite/drawn_for_64p_only_request", Test_SpriteIsDrawnFor64pOnlyRequest},
    {"sprite/frame_shadow_inside_sprite_region",
     Test_FrameShadowInsideSpriteRegion},
    {"sprite/scaled_sprite_blocks_reuse", Test_ScaledSpriteBlocksReuse},
    {"sprite/layer_mode_end_to_end", Test_SpriteInLayerModeEndToEnd},
    {"colorize/monochrome_frame_blocks_reuse", Test_MonochromeFrameBlocksReuse},
    {"scenes/stored_data_keeps_timers", Test_SceneDataKeepsAutoStartAndEndHold},
    {"source/with_scenes", Test_SourceLoadWithScenes},
    {"crom/settings_block", Test_CromSettingsBlock},
    {"crom/settings_lights", Test_CromSettingsLights},
    {"crom/settings_original_only_sets", Test_CromSettingsOriginalOnlySets},
    {"crom/settings_scene_frames", Test_CromSettingsSceneFrames},
    {"crom/settings_dof_events", Test_CromSettingsDofEvents},
    {"crom/settings_frame_triggers", Test_CromSettingsFrameTriggers},
    {"crom/settings_scene_variants", Test_CromSettingsSceneVariants},
    {"crom/settings_scene_follow_ups", Test_CromSettingsSceneFollowUps},
    {"crom/settings_scene_frame_durations",
     Test_CromSettingsSceneFrameDurations},
    {"crom/settings_scene_starts_with_next_frame",
     Test_CromSettingsSceneStartsWithNextFrame},
    {"crom/settings_sprite_offsets", Test_CromSettingsSpriteOffsets},
    {"source/builds_the_croms_colorization",
     Test_SourceBuildsTheCromsColorization},
    {"source/rom_name_comes_from_the_file", Test_RomNameComesFromTheFile},
    {"upscale/background_scene_keeps_text_shape",
     Test_BackgroundSceneKeepsTextShape},
    {"upscale/background_scene_rounds_zone_corners",
     Test_BackgroundSceneRoundsZoneCorners},
    {"upscale/background_keeps_dynamic_shape",
     Test_BackgroundKeepsDynamicShape},
    {"scene/load_forgets_the_running_scene", Test_LoadForgetsTheRunningScene},
    {"scene/steps_back_and_forth", Test_SceneStepsBackAndForth},
    {"load/unused_extra_dynamic_data_is_dropped",
     Test_UnusedExtraDynamicDataIsDropped},
    {"source/writes_no_file", Test_SourceLoadWritesNoFile},
    {"source/failures_are_clean", Test_SourceLoadFailuresAreClean},
    {"load/refuses_raw_files", Test_LoadRefusesRawFiles},
    {"signing/primitives", Test_SigningPrimitives},
    {"signing/certificates", Test_SigningCertificates},
    {"signing/cromc", Test_SigningCromc},
    {"signing/chunked_content", Test_SigningChunkedContent},
    {"signing/notice_frame", Test_SigningNoticeFrame},
    {"signing/notice_text", Test_SigningNoticeText},
    {"signing/unsigned_load_delay", Test_UnsignedLoadDelay},
    {"cromc/colorization_text", Test_ColorizationText},
    {"cromc/development_versions_refused", Test_DevelopmentVersionsRefused},
};

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : NULL;
  int ran = 0;
  // No test waits for the delay of an unsigned cROMc; it is recorded.
  g_unsignedLoadDelay = RecordLoadDelay;
  for (const TestCase& t : kTests) {
    if (filter && !strstr(t.name, filter)) continue;
    g_currentTest = t.name;
    const int before = g_failures;
    t.fn();
    ++ran;
    printf("%-6s %s\n", g_failures == before ? "ok" : "FAILED", t.name);
  }
  printf("\n%d tests, %d checks, %d failures\n", ran, g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
