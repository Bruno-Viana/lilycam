/* 20 candidate looks (same Look format as src/filter.c, so any of them can be pasted
 * straight into the on-device table). Tuned against raw Vita sensor shots: cool/cyan
 * cast, early highlight clipping, noisy blacks.
 *
 *            name          jp           sat   mix (r row / g row / b row)                          exp    con     black point         white point          midtone tint          thr  bloom tint           bs    grain ca  vt   vs */
const Look LOOKS[LOOK_COUNT] = {
    /* sakura: pale pink air. Rose-lavender lifted blacks, blush whites, edges dissolve to white */
    {"sakura",     "桜",        0.80f, {1.06f,0.02f,-0.02f, 0.00f,0.98f,0.02f, 0.00f,0.02f,0.94f}, 1.06f, -0.18f, {.16f,.11f,.15f}, {1.00f,.95f,.96f}, { .03f,-.02f, .01f}, 165, {1.00f,0.84f,0.90f}, .85f,  3, 1, 255, .18f},
    /* kasumi: spring mist. Low bloom threshold = soft-focus glow over everything, milky flat tones */
    {"kasumi",     "霞",        0.70f, {1.03f,0.00f,-0.01f, 0.00f,1.00f,0.00f, 0.00f,0.02f,0.96f}, 1.06f, -0.25f, {.14f,.13f,.15f}, {1.00f,.98f,.96f}, { .02f, .00f, .01f}, 120, {1.00f,0.98f,0.95f}, 1.0f,  2, 1, 255, .30f},
    /* tasogare: dusk. Violet blacks, gold highlights, orange-pink halation */
    {"tasogare",   "黄昏",      1.05f, {1.10f,0.02f,-0.06f, 0.02f,0.96f,0.00f, 0.02f,0.00f,0.92f}, 1.00f,  0.10f, {.12f,.04f,.14f}, {1.00f,.90f,.76f}, { .04f,-.02f,-.02f}, 165, {1.00f,0.70f,0.55f}, .90f,  4, 1,   0, .22f},
    /* hotaru: firefly night. Moss-black shadows, lights bloom yellow-green */
    {"hotaru",     "蛍",        0.95f, {0.96f,0.04f,0.00f, 0.02f,1.02f,0.00f, 0.00f,0.06f,0.88f}, 1.05f,  0.25f, {.02f,.06f,.04f}, {.97f,1.00f,.80f}, {-.01f, .02f,-.02f}, 150, {0.85f,1.00f,0.45f}, 1.1f,  5, 1,   0, .30f},
    /* neon: city night. Violet blacks, magenta whites, red halation, double chroma fringe */
    {"neon",       "ネオン",    1.25f, {1.05f,0.00f,0.02f, -0.02f,0.95f,0.06f, 0.04f,0.02f,1.04f}, 1.00f,  0.35f, {.05f,.02f,.10f}, {1.00f,.92f,1.00f}, { .03f,-.04f, .03f}, 150, {1.00f,0.35f,0.55f}, 1.1f,  4, 2,   0, .30f},
    /* ginen: silver-halide black & white. Red-filter mix for skin, heavy grain, warm paper */
    {"ginen",      "銀塩",      0.00f, {1.10f,0.00f,-0.05f, 0.00f,1.00f,0.00f, 0.00f,0.00f,0.90f}, 1.02f,  0.30f, {.07f,.065f,.06f},{.97f,.95f,.92f}, { .01f, .00f,-.01f}, 200, {1.00f,1.00f,1.00f}, .50f, 12, 0,   0, .30f},
    /* aoyaki: cyanotype. Monochrome printed in prussian blue */
    {"aoyaki",     "青焼",      0.00f, {1.00f,0.00f,0.00f, 0.00f,1.00f,0.00f, 0.00f,0.00f,1.00f}, 1.04f,  0.15f, {.04f,.10f,.22f}, {.86f,.93f,1.00f}, {-.04f, .00f, .03f}, 190, {0.80f,0.90f,1.00f}, .60f,  6, 0,   0, .20f},
    /* natsuyasumi: summer-break disposable. Warm, punchy, heavy grain, dark corners */
    {"natsuyasumi","夏休み",    1.20f, {1.10f,0.02f,-0.06f, 0.00f,1.00f,-0.02f, -0.02f,0.02f,0.90f}, 1.06f, 0.25f, {.07f,.05f,.04f}, {1.00f,.96f,.88f}, { .03f, .00f,-.02f}, 185, {1.00f,0.90f,0.70f}, .60f, 10, 1,   0, .40f},
    /* digikame: 2000s CCD compact. Crisp, saturated, cool-clean whites, colour fringing */
    {"digikame",   "デジカメ",  1.20f, {1.04f,0.00f,-0.02f, 0.00f,1.00f,0.00f, 0.00f,0.02f,0.96f}, 1.04f,  0.30f, {.00f,.01f,.02f}, {.99f,1.00f,1.00f}, { .00f, .00f, .01f}, 200, {0.90f,0.95f,1.00f}, .50f,  2, 2,   0, .10f},
    /* purikura: photo-booth. Blown-bright skin, pink-white glow, white vignette */
    {"purikura",   "プリクラ",  0.90f, {1.08f,0.02f,-0.02f, 0.00f,1.00f,0.02f, 0.00f,0.00f,0.98f}, 1.18f, -0.10f, {.18f,.14f,.18f}, {1.00f,.97f,1.00f}, { .03f,-.01f, .02f}, 150, {1.00f,0.90f,0.96f}, 1.0f,  0, 0, 255, .40f},
    /* kohaku: amber. Golden-hour film, honey whites, brown blacks */
    {"kohaku",     "琥珀",      0.85f, {1.12f,0.04f,-0.06f, 0.04f,1.00f,-0.04f, 0.00f,0.04f,0.78f}, 1.00f, 0.15f, {.10f,.06f,.03f}, {1.00f,.90f,.70f}, { .03f, .01f,-.04f}, 175, {1.00f,0.75f,0.45f}, .80f,  6, 1,   0, .30f},
    /* ramune: soda pop. Mint shadows, pink-white highlights, bright pastel Y2K */
    {"ramune",     "ラムネ",    1.05f, {0.96f,0.02f,0.02f, 0.00f,1.02f,0.02f, 0.00f,0.04f,1.02f}, 1.08f, -0.10f, {.08f,.16f,.18f}, {1.00f,.95f,.98f}, { .00f, .02f, .02f}, 170, {1.00f,0.85f,0.95f}, .80f,  3, 1, 255, .15f},
    /* koke: moss. Japanese-film greens (emerald foliage, cool green shadows), muted */
    {"koke",       "苔",        0.90f, {1.02f,0.00f,-0.02f, -0.02f,1.00f,0.04f, 0.00f,0.08f,0.92f}, 0.98f, 0.15f, {.05f,.09f,.07f}, {.96f,.98f,.90f}, {-.02f, .02f,-.01f}, 195, {0.90f,1.00f,0.85f}, .40f,  6, 0,   0, .25f},
    /* maboroshi: illusion. Soft cross-process: lavender shadows, lime-cream highlights, glow */
    {"maboroshi",  "幻",        0.95f, {1.02f,0.02f,0.00f, 0.00f,1.00f,0.00f, 0.04f,0.00f,0.98f}, 1.06f, -0.15f, {.16f,.10f,.24f}, {.98f,1.00f,.84f}, { .02f, .01f,-.01f}, 140, {0.95f,0.85f,1.00f}, 1.0f,  3, 2, 255, .25f},
    /* ginga: galaxy. Night with indigo blacks and pink-violet starlight bloom */
    {"ginga",      "銀河",      1.05f, {1.00f,0.00f,0.04f, 0.00f,0.94f,0.04f, 0.02f,0.02f,1.06f}, 1.06f, 0.20f, {.05f,.03f,.12f}, {1.00f,.94f,1.00f}, { .02f,-.03f, .03f}, 145, {0.95f,0.75f,1.00f}, 1.1f,  4, 1,   0, .25f},
    /* showa: faded old family print. Cyan dye gone, magenta-red cast, washed blacks */
    {"showa",      "昭和",      0.70f, {1.08f,0.04f,0.00f, 0.02f,0.92f,0.02f, 0.02f,0.04f,0.84f}, 1.02f, 0.05f, {.18f,.10f,.12f}, {.98f,.88f,.78f}, { .04f,-.02f,-.02f}, 200, {1.00f,0.85f,0.75f}, .40f,  9, 1,   0, .30f},
    /* suisai: watercolour. Almost no contrast, chalky pastel, paper-white edges */
    {"suisai",     "水彩",      0.65f, {1.04f,0.00f,-0.02f, 0.00f,1.00f,0.00f, 0.00f,0.02f,0.96f}, 1.10f, -0.35f, {.19f,.18f,.18f}, {1.00f,.99f,.97f}, { .02f, .00f,-.01f}, 190, {1.00f,1.00f,1.00f}, .50f,  2, 0, 255, .35f},
    /* hinata: sunny spot. Daylight cross-process: blue shadows, lemon highlights, contrast */
    {"hinata",     "日向",      1.15f, {1.04f,0.02f,-0.04f, 0.00f,1.02f,-0.02f, 0.00f,0.00f,0.88f}, 1.04f, 0.35f, {.02f,.06f,.14f}, {1.00f,.99f,.82f}, { .01f, .01f,-.03f}, 185, {1.00f,1.00f,0.70f}, .60f,  4, 1,   0, .20f},
    /* natsukashii: instant film. Cyan-green blacks, creamy whites, soft, dark edges */
    {"natsukashii","懐かしい",  0.80f, {1.04f,0.02f,-0.02f, 0.00f,1.00f,0.00f, 0.00f,0.04f,0.94f}, 1.04f, -0.05f, {.10f,.14f,.14f}, {1.00f,.96f,.86f}, { .02f, .01f,-.02f}, 180, {1.00f,0.92f,0.80f}, .60f,  5, 1,   0, .35f},
    /* kirakira: sparkle. Big low-threshold glow, rainbow fringe, candy saturation */
    {"kirakira",   "キラキラ",  1.15f, {1.04f,0.00f,0.00f, 0.00f,1.00f,0.02f, 0.02f,0.00f,1.02f}, 1.04f, 0.05f, {.08f,.06f,.12f}, {1.00f,.98f,1.00f}, { .02f,-.01f, .02f}, 130, {1.00f,0.88f,1.00f}, 1.25f, 2, 2, 255, .12f},
};
