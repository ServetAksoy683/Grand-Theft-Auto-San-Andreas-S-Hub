/*
 * S-Vibe  -  GTA SA Android icin ekran sonrasi (post-process) efekt eklentisi
 *
 * Calisma sekli:
 *   1) Fastman92 plugin loader "libplugin*.so" dosyalarini yukler ve OnPluginLoad() cagirir.
 *   2) Oyun EGL'i Java tarafinda kullandigi icin eglSwapBuffers cagrisi sistem
 *      kutuphanelerinden (libandroid_runtime vb.) gecer. Yuklu tum kutuphanelerin GOT
 *      tablosundaki eglSwapBuffers girdisini kendi fonksiyonumuzla degistiriyoruz.
 *   3) Her karede, swap'tan hemen once ekran goruntusunu dokuya kopyalar, bloom + FXAA +
 *      keskinlestirme + renk derecelendirme + vignette + grain uygular ve ekrana geri cizeriz.
 *   4) Ayarlar: /sdcard/Android/data/<paket>/files/svibe.cfg  (dosya degisince otomatik yenilenir)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include "syms.h"

#define TAG "SVibe"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define EXPORT __attribute__((visibility("default")))

/* ------------------------------------------------------------------ AYARLAR */
typedef struct {
    int   enabled;
    int   fxaa;
    int   bloom_passes;     /* 0 = bloom kapali, 1-2 */
    float bloom, thresh, sharpen, vignette, grain;
    float sat, contrast, exposure, filmic, tint;
    float rays, sunx, suny;
    int   water, sky, corona;
    float aniso, farclip, night_lights, moon, tod;
} Cfg;

static Cfg g_cfg;
static char g_cfg_path[256];
static time_t g_cfg_mtime;

static void preset(Cfg *c, const char *name) {
    /* varsayilan = sinematik, "GTA SA gibi durmasin" havasi */
    c->enabled = 1; c->fxaa = 1; c->bloom_passes = 2;
    c->bloom = 0.55f; c->thresh = 0.60f; c->sharpen = 0.45f;
    c->vignette = 0.45f; c->grain = 0.030f;
    c->sat = 1.18f; c->contrast = 1.10f; c->exposure = 1.10f; c->filmic = 0.60f; c->tint = 0.65f;
    c->rays = 0.0f; c->sunx = 0.5f; c->suny = 0.85f;
    c->water = 1; c->sky = 1; c->corona = 2;
    c->aniso = 16.0f; c->farclip = 1.4f; c->night_lights = 1.8f; c->moon = 1.8f; c->tod = 0.6f;
    if (!name) return;
    if (!strcmp(name, "vivid")) {
        c->bloom = 0.80f; c->sat = 1.45f; c->contrast = 1.18f; c->tint = 0.80f; c->sharpen = 0.60f; c->grain = 0.02f;
    } else if (!strcmp(name, "realistic")) {
        c->bloom = 0.30f; c->sat = 1.05f; c->contrast = 1.05f; c->tint = 0.30f; c->vignette = 0.30f;
        c->grain = 0.020f; c->sharpen = 0.35f; c->filmic = 0.75f;
    } else if (!strcmp(name, "off")) {
        c->enabled = 0; c->water = 0; c->sky = 0; c->corona = 0; c->aniso = 0.f;
        c->farclip = 1.f; c->night_lights = 1.f; c->moon = 1.f; c->tod = 0.f;
    }
}

static const char *DEFAULT_CFG =
"# S-Vibe ayar dosyasi (dosyayi kaydedince oyunda otomatik yenilenir)\n"
"# preset: cinematic | vivid | realistic | off\n"
"preset=cinematic\n"
"# asagidakiler preset'in uzerine yazar. Satirin basina # koyarak kapatabilirsin.\n"
"#enabled=1\n"
"#fxaa=1               # kenar yumusatma 0/1\n"
"#bloom=0.55           # parlama siddeti (0 = kapali)\n"
"#bloom_threshold=0.60 # hangi parlaklik ustu parlasin (0-1)\n"
"#bloom_passes=2       # 1 = hizli, 2 = daha yumusak\n"
"#sharpen=0.45         # keskinlestirme\n"
"#saturation=1.18      # renk canliligi\n"
"#contrast=1.10\n"
"#exposure=1.10        # genel parlaklik\n"
"#filmic=0.60          # sinema tonlamasi (0-1)\n"
"#tint=0.65            # golge mavi / isik turuncu renk tonu\n"
"#vignette=0.45        # kenar karartma\n"
"#grain=0.030          # film greni\n"
"#rays=0.0             # gunes huzmesi (0 = kapali), gunes konumu sabit noktadir\n"
"#sunx=0.5\n"
"#suny=0.85\n"
"# --- Dunya ayarlari (gokyuzu/isik/mesafe icin oyunu YENIDEN BASLAT) ---\n"
"#water=1             # gercekci su shader (0 = oyunun kendi suyu)\n"
"#sky=1               # gun saatine gore gokyuzu/isik/bulut/su rengi\n"
"#tod=0.6             # gun saatine gore ekran renk tonu (0 = kapali)\n"
"#aniso=16            # doku netligi (anisotropik filtre, 0 = kapali)\n"
"#farclip=1.4         # gorus mesafesi carpani (1.0 = orijinal)\n"
"#night_lights=1.8    # gece yer isigi parlakligi\n"
"#moon=1.8            # ay buyuklugu\n"
"#corona_range=2      # lamba/trafik isigi gorunme mesafesi carpani: 1, 2, 4 veya 8\n";

static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

static void cfg_apply(Cfg *c, const char *k, const char *v) {
    float f = (float)atof(v);
    if      (!strcmp(k, "enabled"))         c->enabled = (int)f;
    else if (!strcmp(k, "fxaa"))            c->fxaa = (int)f;
    else if (!strcmp(k, "bloom"))           c->bloom = clampf(f, 0.f, 3.f);
    else if (!strcmp(k, "bloom_threshold")) c->thresh = clampf(f, 0.f, 1.f);
    else if (!strcmp(k, "bloom_passes"))    c->bloom_passes = (int)clampf(f, 0.f, 2.f);
    else if (!strcmp(k, "sharpen"))         c->sharpen = clampf(f, 0.f, 2.f);
    else if (!strcmp(k, "saturation"))      c->sat = clampf(f, 0.f, 3.f);
    else if (!strcmp(k, "contrast"))        c->contrast = clampf(f, 0.5f, 2.f);
    else if (!strcmp(k, "exposure"))        c->exposure = clampf(f, 0.3f, 3.f);
    else if (!strcmp(k, "filmic"))          c->filmic = clampf(f, 0.f, 1.f);
    else if (!strcmp(k, "tint"))            c->tint = clampf(f, 0.f, 1.5f);
    else if (!strcmp(k, "vignette"))        c->vignette = clampf(f, 0.f, 1.5f);
    else if (!strcmp(k, "grain"))           c->grain = clampf(f, 0.f, 0.3f);
    else if (!strcmp(k, "rays"))            c->rays = clampf(f, 0.f, 2.f);
    else if (!strcmp(k, "sunx"))            c->sunx = clampf(f, -1.f, 2.f);
    else if (!strcmp(k, "suny"))            c->suny = clampf(f, -1.f, 2.f);
    else if (!strcmp(k, "water"))           c->water = (int)f;
    else if (!strcmp(k, "sky"))             c->sky = (int)f;
    else if (!strcmp(k, "corona_range"))    c->corona = (f >= 7.f) ? 8 : (f >= 3.f) ? 4 : (f >= 1.5f) ? 2 : 1;
    else if (!strcmp(k, "aniso"))           c->aniso = clampf(f, 0.f, 16.f);
    else if (!strcmp(k, "farclip"))         c->farclip = clampf(f, 1.f, 2.f);
    else if (!strcmp(k, "night_lights"))    c->night_lights = clampf(f, 1.f, 3.f);
    else if (!strcmp(k, "moon"))            c->moon = clampf(f, 1.f, 4.f);
    else if (!strcmp(k, "tod"))             c->tod = clampf(f, 0.f, 1.5f);
}

static void cfg_load(void) {
    struct stat st;
    preset(&g_cfg, "cinematic");
    if (stat(g_cfg_path, &st) != 0) {
        FILE *w = fopen(g_cfg_path, "w");
        if (w) { fputs(DEFAULT_CFG, w); fclose(w); LOGI("varsayilan ayar yazildi: %s", g_cfg_path); }
        else   { LOGE("ayar dosyasi yazilamadi (%s): %s", g_cfg_path, strerror(errno)); }
        return;
    }
    g_cfg_mtime = st.st_mtime;
    FILE *f = fopen(g_cfg_path, "r");
    if (!f) return;
    char line[160], key[64], val[64];
    /* 1. tur: preset */
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        if (sscanf(line, " %63[^=\r\n ] = %63[^#\r\n ]", key, val) == 2 && !strcmp(key, "preset")) preset(&g_cfg, val);
    }
    rewind(f);
    /* 2. tur: tek tek degerler */
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        if (sscanf(line, " %63[^=\r\n ] = %63[^#\r\n ]", key, val) == 2 && strcmp(key, "preset")) cfg_apply(&g_cfg, key, val);
    }
    fclose(f);
    LOGI("ayar yuklendi: enabled=%d bloom=%.2f sat=%.2f", g_cfg.enabled, g_cfg.bloom, g_cfg.sat);
}

static void cfg_poll(void) {
    struct stat st;
    if (stat(g_cfg_path, &st) == 0 && st.st_mtime != g_cfg_mtime) cfg_load();
}

static void cfg_init_path(void) {
    char pkg[128] = "com.rockstargames.gtasa";
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (f) { char b[128] = {0}; if (fgets(b, sizeof b, f) && b[0]) { strncpy(pkg, b, sizeof pkg - 1); } fclose(f); }
    char dir[200];
    snprintf(dir, sizeof dir, "/sdcard/Android/data/%s/files", pkg);
    mkdir(dir, 0777);
    snprintf(g_cfg_path, sizeof g_cfg_path, "%s/svibe.cfg", dir);
}

/* ------------------------------------------------------------------ SHADER'LAR */
static const char *VS =
"attribute vec2 aPos;\n"
"varying vec2 uv;\n"
"void main(){uv=aPos*.5+.5;gl_Position=vec4(aPos,0.,1.);}\n";

static const char *FS_BRIGHT =
"precision mediump float;\n"
"varying vec2 uv;\n"
"uniform sampler2D uScene;\n"
"uniform vec2 uTexel;\n"
"uniform float uThresh;\n"
"void main(){\n"
" vec3 c=texture2D(uScene,uv+vec2(-2.,-2.)*uTexel).rgb+texture2D(uScene,uv+vec2(2.,-2.)*uTexel).rgb\n"
"  +texture2D(uScene,uv+vec2(-2.,2.)*uTexel).rgb+texture2D(uScene,uv+vec2(2.,2.)*uTexel).rgb;\n"
" c*=.25;\n"
" float l=dot(c,vec3(.299,.587,.114));\n"
" c*=max(l-uThresh,0.)/max(l,.001);\n"
" gl_FragColor=vec4(c*2.2,1.);\n"
"}\n";

static const char *FS_BLUR =
"precision mediump float;\n"
"varying vec2 uv;\n"
"uniform sampler2D uTex;\n"
"uniform vec2 uDir;\n"
"void main(){\n"
" vec3 c=texture2D(uTex,uv).rgb*.227027\n"
"  +(texture2D(uTex,uv+uDir*1.3846).rgb+texture2D(uTex,uv-uDir*1.3846).rgb)*.316216\n"
"  +(texture2D(uTex,uv+uDir*3.2308).rgb+texture2D(uTex,uv-uDir*3.2308).rgb)*.0702703;\n"
" gl_FragColor=vec4(c,1.);\n"
"}\n";

static const char *FS_COMP =
"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
"precision highp float;\n"
"#else\n"
"precision mediump float;\n"
"#endif\n"
"varying vec2 uv;\n"
"uniform sampler2D uScene;\n"
"uniform sampler2D uBloom;\n"
"uniform vec2 uTexel;\n"
"uniform vec4 uA;\n"   /* bloom, sharpen, vignette, grain */
"uniform vec4 uB;\n"   /* sat, contrast, exposure, fxaa */
"uniform vec4 uC;\n"   /* tint, frame, rays, filmic */
"uniform vec2 uSun;\n"
"uniform vec3 uTod;\n"
"float lum(vec3 c){return dot(c,vec3(.299,.587,.114));}\n"
"vec3 aces(vec3 x){return clamp((x*(2.51*x+.03))/(x*(2.43*x+.59)+.14),0.,1.);}\n"
"vec3 rays(vec2 p){\n"
" vec2 d=(uSun-p)*.0625;vec3 a=vec3(0.);float w=1.;\n"
" for(int i=0;i<12;i++){p+=d;a+=texture2D(uBloom,p).rgb*w;w*=.92;}\n"
" return a*.1;\n"
"}\n"
"void main(){\n"
" vec3 m=texture2D(uScene,uv).rgb;\n"
" vec3 c=m;\n"
" vec3 nw=texture2D(uScene,uv+vec2(-1.,-1.)*uTexel).rgb;\n"
" vec3 ne=texture2D(uScene,uv+vec2(1.,-1.)*uTexel).rgb;\n"
" vec3 sw=texture2D(uScene,uv+vec2(-1.,1.)*uTexel).rgb;\n"
" vec3 se=texture2D(uScene,uv+vec2(1.,1.)*uTexel).rgb;\n"
" float lm=lum(m),lnw=lum(nw),lne=lum(ne),lsw=lum(sw),lse=lum(se);\n"
" float lmin=min(lm,min(min(lnw,lne),min(lsw,lse)));\n"
" float lmax=max(lm,max(max(lnw,lne),max(lsw,lse)));\n"
" if(uB.w>.5){\n"
"  vec2 dir=vec2(-((lnw+lne)-(lsw+lse)),((lnw+lsw)-(lne+lse)));\n"
"  float red=max((lnw+lne+lsw+lse)*.03125,.0078125);\n"
"  float rcp=1./(min(abs(dir.x),abs(dir.y))+red);\n"
"  dir=clamp(dir*rcp,-8.,8.)*uTexel;\n"
"  vec3 a=.5*(texture2D(uScene,uv+dir*(-.1666667)).rgb+texture2D(uScene,uv+dir*.1666667).rgb);\n"
"  vec3 b=a*.5+.25*(texture2D(uScene,uv+dir*-.5).rgb+texture2D(uScene,uv+dir*.5).rgb);\n"
"  float lb=lum(b);\n"
"  c=(lb<lmin||lb>lmax)?a:b;\n"
" }\n"
" c+=(m-(nw+ne+sw+se)*.25)*uA.y;\n"
" vec3 bl=texture2D(uBloom,uv).rgb;\n"
" c=c*uB.z+bl*uA.x;\n"
" if(uC.z>0.)c+=rays(uv)*uC.z*vec3(1.,.85,.65);\n"
" c=max(c,0.);\n"
" c=mix(clamp(c,0.,1.),aces(c),uC.w);\n"
" c=mix(vec3(lum(c)),c,uB.x);\n"
" c=clamp((c-.5)*uB.y+.5,0.,1.);\n"
" float l=lum(c);\n"
" c*=mix(vec3(1.),mix(vec3(.94,1.,1.07),vec3(1.07,1.,.92),smoothstep(.15,.75,l)),uC.x);\n"
" c*=uTod;\n"
" vec2 q=uv-.5;q.x*=uTexel.y/uTexel.x;\n"
" c*=1.-dot(q,q)*uA.z*1.7;\n"
" float n=fract(52.9829189*fract(dot(gl_FragCoord.xy+uC.y,vec2(.06711056,.00583715))));\n"
" c+=(n-.5)*uA.w;\n"
" gl_FragColor=vec4(c,1.);\n"
"}\n";

/* ------------------------------------------------------------------ GL KAYNAKLARI */
typedef struct {
    EGLContext ctx;
    int w, h, bw, bh;
    GLuint texScene, texA, texB, fboA, fboB, vbo;
    GLuint pBright, pBlur, pComp;
    GLint  uBr_scene, uBr_texel, uBr_thresh;
    GLint  uBl_tex, uBl_dir;
    GLint  uC_scene, uC_bloom, uC_texel, uC_A, uC_B, uC_C, uC_sun, uC_tod;
    int    bloom_ok, ready, failed;
} Res;

static Res g_res;
static unsigned g_frame;
static int g_busy;
static EGLBoolean (*g_real_swap)(EGLDisplay, EGLSurface);

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {0}; glGetShaderInfoLog(s, sizeof log - 1, NULL, log);
        LOGE("shader derlenemedi (%s): %s", type == GL_VERTEX_SHADER ? "VS" : "FS", log);
        glDeleteShader(s); return 0;
    }
    return s;
}

static GLuint make_prog(const char *vs, const char *fs) {
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(v); glDeleteShader(f);
    if (!ok) { LOGE("program baglanamadi"); glDeleteProgram(p); return 0; }
    return p;
}

static GLuint make_tex(int w, int h, GLenum fmt) {
    GLuint t; glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, NULL);
    return t;
}

static GLuint make_fbo(GLuint tex) {
    GLuint f; glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { glDeleteFramebuffers(1, &f); return 0; }
    return f;
}

static void free_targets(Res *r) {
    if (r->texScene) glDeleteTextures(1, &r->texScene);
    if (r->texA)     glDeleteTextures(1, &r->texA);
    if (r->texB)     glDeleteTextures(1, &r->texB);
    if (r->fboA)     glDeleteFramebuffers(1, &r->fboA);
    if (r->fboB)     glDeleteFramebuffers(1, &r->fboB);
    r->texScene = r->texA = r->texB = r->fboA = r->fboB = 0;
}

static void make_targets(Res *r, int w, int h) {
    r->w = w; r->h = h;
    r->bw = w / 4 > 1 ? w / 4 : 1;
    r->bh = h / 4 > 1 ? h / 4 : 1;
    r->texScene = make_tex(w, h, GL_RGB);
    r->texA = make_tex(r->bw, r->bh, GL_RGBA);
    r->texB = make_tex(r->bw, r->bh, GL_RGBA);
    r->fboA = make_fbo(r->texA);
    r->fboB = make_fbo(r->texB);
    r->bloom_ok = (r->fboA && r->fboB);
    if (!r->bloom_ok) LOGE("bloom FBO olusturulamadi, bloom kapali");
}

static void init_all(Res *r, EGLContext ctx, int w, int h) {
    memset(r, 0, sizeof *r);
    r->ctx = ctx;
    r->pBright = make_prog(VS, FS_BRIGHT);
    r->pBlur   = make_prog(VS, FS_BLUR);
    r->pComp   = make_prog(VS, FS_COMP);
    if (!r->pBright || !r->pBlur || !r->pComp) { r->failed = 1; LOGE("efekt devre disi (shader hatasi)"); return; }
    r->uBr_scene = glGetUniformLocation(r->pBright, "uScene");
    r->uBr_texel = glGetUniformLocation(r->pBright, "uTexel");
    r->uBr_thresh = glGetUniformLocation(r->pBright, "uThresh");
    r->uBl_tex = glGetUniformLocation(r->pBlur, "uTex");
    r->uBl_dir = glGetUniformLocation(r->pBlur, "uDir");
    r->uC_scene = glGetUniformLocation(r->pComp, "uScene");
    r->uC_bloom = glGetUniformLocation(r->pComp, "uBloom");
    r->uC_texel = glGetUniformLocation(r->pComp, "uTexel");
    r->uC_A = glGetUniformLocation(r->pComp, "uA");
    r->uC_B = glGetUniformLocation(r->pComp, "uB");
    r->uC_C = glGetUniformLocation(r->pComp, "uC");
    r->uC_sun = glGetUniformLocation(r->pComp, "uSun");
    r->uC_tod = glGetUniformLocation(r->pComp, "uTod");
    static const GLfloat quad[8] = { -1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f };
    glGenBuffers(1, &r->vbo);
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    make_targets(r, w, h);
    r->ready = 1;
    LOGI("hazir: %dx%d, bloom=%dx%d ok=%d", w, h, r->bw, r->bh, r->bloom_ok);
}

/* ------------------------------------------------------------------ GL DURUM KAYDI */
typedef struct {
    GLint prog, arrayBuf, elemBuf, fbo, activeTex, tex0, tex1, vp[4];
    GLboolean scissor, depth, blend, cull, stencil, dither, polyoff, a2c, cmask[4];
    GLint a0_en, a0_size, a0_type, a0_norm, a0_stride, a0_buf;
    void *a0_ptr;
} GLState;

static void en(GLenum cap, GLboolean on) { if (on) glEnable(cap); else glDisable(cap); }

static void state_save(GLState *s) {
    glGetIntegerv(GL_CURRENT_PROGRAM, &s->prog);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &s->arrayBuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &s->elemBuf);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s->fbo);
    glGetIntegerv(GL_VIEWPORT, s->vp);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &s->activeTex);
    glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->tex0);
    glActiveTexture(GL_TEXTURE1); glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->tex1);
    s->scissor = glIsEnabled(GL_SCISSOR_TEST);
    s->depth = glIsEnabled(GL_DEPTH_TEST);
    s->blend = glIsEnabled(GL_BLEND);
    s->cull = glIsEnabled(GL_CULL_FACE);
    s->stencil = glIsEnabled(GL_STENCIL_TEST);
    s->dither = glIsEnabled(GL_DITHER);
    s->polyoff = glIsEnabled(GL_POLYGON_OFFSET_FILL);
    s->a2c = glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glGetBooleanv(GL_COLOR_WRITEMASK, s->cmask);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &s->a0_en);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &s->a0_size);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &s->a0_type);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &s->a0_norm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &s->a0_stride);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &s->a0_buf);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &s->a0_ptr);
}

static void state_restore(const GLState *s) {
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)s->a0_buf);
    if (s->a0_size > 0)
        glVertexAttribPointer(0, s->a0_size, (GLenum)s->a0_type, (GLboolean)s->a0_norm, s->a0_stride, s->a0_ptr);
    if (s->a0_en) glEnableVertexAttribArray(0); else glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)s->arrayBuf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)s->elemBuf);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, (GLuint)s->tex0);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, (GLuint)s->tex1);
    glActiveTexture((GLenum)s->activeTex);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)s->fbo);
    glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
    glUseProgram((GLuint)s->prog);
    en(GL_SCISSOR_TEST, s->scissor); en(GL_DEPTH_TEST, s->depth); en(GL_BLEND, s->blend);
    en(GL_CULL_FACE, s->cull); en(GL_STENCIL_TEST, s->stencil); en(GL_DITHER, s->dither);
    en(GL_POLYGON_OFFSET_FILL, s->polyoff); en(GL_SAMPLE_ALPHA_TO_COVERAGE, s->a2c);
    glColorMask(s->cmask[0], s->cmask[1], s->cmask[2], s->cmask[3]);
}

/* ------------------------------------------------------------------ KARE ISLEME */
static void draw_quad(const Res *r) {
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void bind_tex(int unit, GLuint t) { glActiveTexture(GL_TEXTURE0 + unit); glBindTexture(GL_TEXTURE_2D, t); }

static void blur_pass(Res *r, GLuint srcTex, GLuint dstFbo, float dx, float dy) {
    glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
    glViewport(0, 0, r->bw, r->bh);
    glUseProgram(r->pBlur);
    bind_tex(0, srcTex);
    glUniform1i(r->uBl_tex, 0);
    glUniform2f(r->uBl_dir, dx, dy);
    draw_quad(r);
}

static float tod_hour(void);
static void tod_eval(float h, float *tint, float *sat, float *bloom, float *expo);

static void process(EGLDisplay dpy, EGLSurface surf) {
    EGLContext ctx = eglGetCurrentContext();
    if (ctx == EGL_NO_CONTEXT || eglGetCurrentSurface(EGL_DRAW) != surf) return;
    EGLint w = 0, h = 0;
    if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &w) || !eglQuerySurface(dpy, surf, EGL_HEIGHT, &h) || w < 64 || h < 64) return;

    if ((g_frame++ & 127) == 0) cfg_poll();
    if (!g_cfg.enabled) return;

    Res *r = &g_res;
    float tint[3] = {1.f, 1.f, 1.f}, tsat = 1.f, tbloom = 1.f, texpo = 1.f;
    float hour = tod_hour();
    if (g_cfg.tod > 0.001f && hour >= 0.f) {
        tod_eval(hour, tint, &tsat, &tbloom, &texpo);
        float k = g_cfg.tod;
        for (int i = 0; i < 3; i++) tint[i] = 1.f + (tint[i] - 1.f) * k;
        tsat = 1.f + (tsat - 1.f) * k; tbloom = 1.f + (tbloom - 1.f) * k; texpo = 1.f + (texpo - 1.f) * k;
    }
    float nf = clampf((tbloom - 1.f) * 1.2f, 0.f, 1.f);
    float thr = clampf(g_cfg.thresh - 0.10f * nf, 0.15f, 1.f);
    GLState st;
    state_save(&st);

    if (r->ctx != ctx || (!r->ready && !r->failed)) {
        if (r->ctx != ctx) LOGI("yeni GL context, kaynaklar yeniden kuruluyor");
        init_all(r, ctx, w, h);
    } else if (r->ready && (r->w != w || r->h != h)) {
        free_targets(r);
        make_targets(r, w, h);
    }
    if (!r->ready) { state_restore(&st); return; }

    /* ortak durum: her seyi kapat */
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST); glDisable(GL_DITHER);
    glDisable(GL_POLYGON_OFFSET_FILL); glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    /* 1) ekran goruntusunu dokuya kopyala */
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    bind_tex(0, r->texScene);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);

    /* 2) bloom: parlak alan -> bulaniklastir */
    int doBloom = r->bloom_ok && g_cfg.bloom > 0.001f && g_cfg.bloom_passes > 0;
    if (doBloom) {
        glBindFramebuffer(GL_FRAMEBUFFER, r->fboA);
        glViewport(0, 0, r->bw, r->bh);
        glUseProgram(r->pBright);
        bind_tex(0, r->texScene);
        glUniform1i(r->uBr_scene, 0);
        glUniform2f(r->uBr_texel, 1.f / (float)w, 1.f / (float)h);
        glUniform1f(r->uBr_thresh, thr);
        draw_quad(r);
        for (int i = 0; i < g_cfg.bloom_passes; i++) {
            blur_pass(r, r->texA, r->fboB, 1.f / (float)r->bw, 0.f);
            blur_pass(r, r->texB, r->fboA, 0.f, 1.f / (float)r->bh);
        }
    }

    /* 3) son birlestirme -> ekran */
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glUseProgram(r->pComp);
    bind_tex(0, r->texScene);
    bind_tex(1, doBloom ? r->texA : r->texScene);
    glUniform1i(r->uC_scene, 0);
    glUniform1i(r->uC_bloom, 1);
    glUniform2f(r->uC_texel, 1.f / (float)w, 1.f / (float)h);
    glUniform4f(r->uC_A, doBloom ? g_cfg.bloom * tbloom : 0.f, g_cfg.sharpen, g_cfg.vignette, g_cfg.grain);
    glUniform4f(r->uC_B, g_cfg.sat * tsat, g_cfg.contrast, g_cfg.exposure * texpo, g_cfg.fxaa ? 1.f : 0.f);
    glUniform4f(r->uC_C, g_cfg.tint, (float)(g_frame & 255) * 1.37f, doBloom ? g_cfg.rays : 0.f, g_cfg.filmic);
    glUniform2f(r->uC_sun, g_cfg.sunx, g_cfg.suny);
    glUniform3f(r->uC_tod, tint[0], tint[1], tint[2]);
    draw_quad(r);

    state_restore(&st);
}

static void periodic(void);

static EGLBoolean hook_swap(EGLDisplay dpy, EGLSurface surf) {
    if (!g_busy) { g_busy = 1; periodic(); process(dpy, surf); g_busy = 0; }
    return g_real_swap(dpy, surf);
}

/* ------------------------------------------------------------------ OYUN SEMBOLLERI */
static void *g_gta;
static void *gsym(const char *n) {
    if (!g_gta) g_gta = dlopen("libGTASA.so", RTLD_NOW);
    return g_gta ? dlsym(g_gta, n) : NULL;
}

static uint8_t  *g_t8[T8_COUNT];
static int16_t  *g_t16[T16_COUNT];
static volatile uint8_t *g_clkH, *g_clkM;
static float    *g_sunvec;
static int g_sym_done, g_tc_ok, g_tc_applied, g_tc_warned;
static uint8_t g_probe;
static unsigned g_tick;
#define TC_PROBE_IDX (4 * 23 + 0)

static void syms_init(void) {
    if (g_sym_done) return;
    g_sym_done = 1;
    int miss = 0;
    for (int i = 0; i < T8_COUNT; i++)  { g_t8[i]  = (uint8_t *)gsym(T8_NAME[i]);  if (!g_t8[i])  { miss++; LOGE("sembol yok: %s", T8_NAME[i]); } }
    for (int i = 0; i < T16_COUNT; i++) { g_t16[i] = (int16_t *)gsym(T16_NAME[i]); if (!g_t16[i]) { miss++; LOGE("sembol yok: %s", T16_NAME[i]); } }
    g_clkH = (volatile uint8_t *)gsym(SYM_CLOCK_H);
    g_clkM = (volatile uint8_t *)gsym(SYM_CLOCK_M);
    g_sunvec = (float *)gsym(SYM_SUNVEC);
    g_tc_ok = (miss == 0);
    LOGI("semboller: eksik=%d saat=%d gunes=%d", miss, g_clkH && g_clkM, g_sunvec != NULL);
}

/* ------------------------------------------------------------------ GUN SAATI -> EKRAN TONU */
typedef struct { float h, tint[3], sat, bloom, expo; } TodKey;
static const TodKey KEYS[10] = {
    { 0.00f, {.82f, .94f, 1.22f}, .90f, 1.6f, 1.00f },   /* gece */
    { 4.50f, {.88f, .93f, 1.16f}, .92f, 1.5f, 1.00f },   /* safak oncesi */
    { 6.00f, {1.18f, 1.00f, .86f}, 1.10f, 1.3f, 1.02f }, /* gun dogumu */
    { 8.00f, {1.04f, 1.01f, .97f}, 1.05f, 1.0f, 1.00f }, /* sabah */
    {12.00f, {1.00f, 1.00f, 1.00f}, 1.05f, .85f, .98f }, /* ogle */
    {16.50f, {1.06f, 1.00f, .94f}, 1.08f, 1.0f, 1.00f }, /* ikindi */
    {18.50f, {1.24f, .98f, .78f}, 1.22f, 1.4f, 1.04f },  /* gun batimi (turuncu) */
    {19.75f, {1.12f, .88f, 1.02f}, 1.10f, 1.5f, 1.00f }, /* alacakaranlik */
    {21.00f, {.86f, .95f, 1.20f}, .92f, 1.6f, 1.00f },   /* gece mavisi */
    {24.00f, {.82f, .94f, 1.22f}, .90f, 1.6f, 1.00f }
};

static float tod_hour(void) {
    if (!g_clkH || !g_clkM) return -1.f;
    float h = (float)*g_clkH + (float)*g_clkM / 60.f;
    return (h >= 0.f && h < 24.f) ? h : -1.f;
}

static void tod_eval(float h, float *tint, float *sat, float *bloom, float *expo) {
    int i = 0;
    while (i < 8 && KEYS[i + 1].h <= h) i++;
    const TodKey *a = &KEYS[i], *b = &KEYS[i + 1];
    float t = (h - a->h) / (b->h - a->h);
    t = t * t * (3.f - 2.f * t);
    for (int c = 0; c < 3; c++) tint[c] = a->tint[c] + (b->tint[c] - a->tint[c]) * t;
    *sat   = a->sat   + (b->sat   - a->sat)   * t;
    *bloom = a->bloom + (b->bloom - a->bloom) * t;
    *expo  = a->expo  + (b->expo  - a->expo)  * t;
}

/* ------------------------------------------------------------------ ZAMAN-RENK TABLOSU (gokyuzu, isik, bulut, su, mesafe) */
/* zaman dilimleri: 0=00:00 1=05:00 2=06:00 3=07:00 4=12:00 5=19:00 6=20:00 7=22:00 ; hava 23 adet ; indeks = dilim*23 + hava */
static const float SKYTOP[8][3] = {{6,10,28},{22,28,62},{70,90,150},{60,120,205},{36,104,208},{64,96,168},{42,48,110},{10,14,40}};
static const float SKYBOT[8][3] = {{14,20,44},{60,56,92},{255,150,90},{150,190,235},{170,205,235},{255,170,95},{200,90,85},{24,26,56}};
static const float CLOUDB[8][3] = {{22,26,44},{80,70,100},{255,170,130},{230,225,235},{245,248,255},{255,190,130},{200,110,120},{28,30,54}};
static const float SUNC[8][3]   = {{200,210,255},{180,190,240},{255,190,120},{255,235,200},{255,252,235},{255,190,110},{255,120,80},{190,200,250}};
static const float AMBM[8][3]   = {{.85f,.95f,1.30f},{.95f,.95f,1.15f},{1.20f,1.00f,.85f},{1.08f,1.02f,.95f},{1.f,1.f,1.f},{1.18f,1.00f,.82f},{1.05f,.85f,.95f},{.85f,.95f,1.30f}};
static const float WATERC[8][3] = {{10,28,48},{22,40,70},{70,95,120},{30,110,150},{20,120,165},{70,105,130},{50,60,95},{12,26,50}};

/* hava sinifi: 3 acik, 2 puslu/bulutlu, 1 yagmur/sis/kum, 0 atla (su alti, ozel) */
static const signed char WCLASS[23] = {3,3,2,2,2, 3,3,2,1,1, 3,3,2, 3,3,2,1, 3,3,1, 0,0,0};

static void wk(int w, float *ksky, float *klight) {
    switch (WCLASS[w]) {
        case 3:  *ksky = .80f; *klight = 1.0f; break;
        case 2:  *ksky = .45f; *klight = .60f; break;
        case 1:  *ksky = .18f; *klight = .30f; break;
        default: *ksky = 0.f;  *klight = 0.f;  break;
    }
}

static void mix8(uint8_t *a, int i, float target, float k) {
    float v = (float)a[i];
    v += (target - v) * k;
    a[i] = (uint8_t)(v < 0.f ? 0.f : (v > 255.f ? 255.f : v + .5f));
}
static void mul8(uint8_t *a, int i, float m) {
    float v = (float)a[i] * m;
    a[i] = (uint8_t)(v < 0.f ? 0.f : (v > 255.f ? 255.f : v + .5f));
}

static int tc_loaded(int *layout_ok) {
    int s0 = 0, s4 = 0;
    for (int w = 0; w < 23; w++) { s0 += g_t8[T8_nSkyTopBlue][0 * 23 + w]; s4 += g_t8[T8_nSkyTopBlue][4 * 23 + w]; }
    if (s0 == 0 && s4 == 0) return 0;                 /* tablo henuz yuklenmedi */
    *layout_ok = (s4 > s0 + 23 * 20);                 /* ogle gece'den belirgin parlak olmali */
    return 1;
}

static void tc_apply(void) {
    for (int s = 0; s < 8; s++) {
        for (int w = 0; w < 23; w++) {
            float ks, kl; wk(w, &ks, &kl);
            int i = s * 23 + w;
            if (WCLASS[w] != 0) {
                for (int c = 0; c < 3; c++) {
                    mix8(g_t8[T8_nSkyTopRed + c],              i, SKYTOP[s][c], ks);
                    mix8(g_t8[T8_nSkyBottomRed + c],           i, SKYBOT[s][c], ks);
                    mix8(g_t8[T8_nFluffyCloudsBottomRed + c],  i, CLOUDB[s][c], ks);
                    mix8(g_t8[T8_nLowCloudsRed + c],           i, CLOUDB[s][c] * .92f, ks * .8f);
                    mix8(g_t8[T8_nSunCoreRed + c],             i, SUNC[s][c], ks);
                    mix8(g_t8[T8_nSunCoronaRed + c],           i, SUNC[s][c], ks);
                    mix8(g_t8[T8_fWaterRed + c],               i, WATERC[s][c], ks * .7f);
                    float m = 1.f + (AMBM[s][c] - 1.f) * kl;
                    mul8(g_t8[T8_nAmbientRed + c],             i, m);
                    mul8(g_t8[T8_nAmbientRed_Obj + c],         i, m);
                }
            }
            if (w != 20) {                               /* 20 = su alti */
                if (s == 0 || s == 1 || s == 6 || s == 7) mul8(g_t8[T8_fLightsOnGroundBrightness], i, g_cfg.night_lights);
                if (g_cfg.farclip > 1.001f) {
                    int fc = (int)((float)g_t16[T16_fFarClip][i] * g_cfg.farclip);
                    int fs = (int)((float)g_t16[T16_fFogStart][i] * g_cfg.farclip);
                    g_t16[T16_fFarClip][i]  = (int16_t)(fc > 1600 ? 1600 : fc);
                    g_t16[T16_fFogStart][i] = (int16_t)(fs > 1400 ? 1400 : fs);
                }
            }
        }
    }
}

static void tc_tick(void) {
    if (!g_cfg.sky) return;
    syms_init();
    if (!g_tc_ok) return;
    int layout = 0;
    if (!tc_loaded(&layout)) return;
    if (g_tc_applied && g_t8[T8_nSkyTopRed][TC_PROBE_IDX] == g_probe) return;
    if (!layout) { if (!g_tc_warned) { g_tc_warned = 1; LOGE("zaman-renk tablosu beklenen duzende degil, gokyuzu degisikligi atlandi"); } return; }
    tc_apply();
    g_probe = g_t8[T8_nSkyTopRed][TC_PROBE_IDX];
    g_tc_applied = 1;
    LOGI("gokyuzu/isik tablosu uygulandi");
}

/* ------------------------------------------------------------------ SU SHADER YENIDEN YAZIMI */
static const char *WATER_VS_DECL =
"varying highp vec3 Out_WP;\nvarying highp vec3 Out_VV;\nvarying highp vec3 Out_WL;\nvarying highp float Out_WT;\nuniform vec3 uSVSun;\n";
static const char *WATER_VS_ASSIGN =
"\nOut_WP=WorldPos.xyz;Out_VV=CameraPosition.xyz-WorldPos.xyz;Out_WL=uSVSun;Out_WT=WaterSpecs.x;\n";
static const char *WATER_FS_DECL =
"varying highp vec3 Out_WP;\nvarying highp vec3 Out_VV;\nvarying highp vec3 Out_WL;\nvarying highp float Out_WT;\n";

static const char *WATER_FS_A =
"{\n"
" highp vec2 wp=Out_WP.xy;highp float wt=Out_WT;\n"
" vec2 d1=vec2(.900,.436),d2=vec2(-.500,.866),d3=vec2(.199,-.980),d4=vec2(-.951,-.309),d5=vec2(.600,.800);\n"
" float a1=dot(wp,d1)*.43+wt*1.15,a2=dot(wp,d2)*.78+wt*1.55,a3=dot(wp,d3)*1.65+wt*2.25,a4=dot(wp,d4)*3.10+wt*3.05,a5=dot(wp,d5)*6.30+wt*4.40;\n"
" vec2 g=d1*cos(a1)*.050+d2*cos(a2)*.040+d3*cos(a3)*.028+d4*cos(a4)*.018+d5*cos(a5)*.010;\n"
" float hh=sin(a1)*.50+sin(a2)*.30+sin(a3)*.12+sin(a4)*.06+sin(a5)*.02;\n"
" vec3 V=normalize(Out_VV);\n"
" float fd=clamp(length(Out_VV)/220.,0.,1.);\n"
" float h0=texture2D(EnvMap,Out_WaterDetail).x;\n"
" float h1=texture2D(EnvMap,Out_WaterDetail+vec2(.006,0.)).x;\n"
" float h2=texture2D(EnvMap,Out_WaterDetail+vec2(0.,.006)).x;\n"
" g=g*(1.-fd*.65)+vec2(h1-h0,h2-h0)*(1.2-fd);\n"
" vec3 N=normalize(vec3(-g,1.));\n"
" vec3 Ls=Out_WL;float ll=length(Ls);\n"
" Ls=ll>.1?Ls/ll:normalize(vec3(.35,.25,.9));\n"
" float ndv=clamp(dot(N,V),0.,1.);\n"
" float fr=clamp((.02+.98*pow(1.-ndv,5.))*1.8+.04,0.,1.);\n"
" vec3 fg=";
static const char *WATER_FS_B =
";\n"
" vec3 R=reflect(-V,N);\n"
" vec3 sky=mix(fg,fg*vec3(.55,.75,1.15),pow(clamp(R.z,0.,1.),.6));\n"
" vec3 body=Out_Color.rgb*(.55+.65*ndv)*(.85+.3*h0);\n"
" vec3 H=normalize(Ls+V);\n"
" float nh=max(dot(N,H),0.);\n"
" float sunUp=smoothstep(-.02,.25,Ls.z);\n"
" vec3 sc=mix(vec3(1.,.48,.20),vec3(1.,.95,.85),smoothstep(.08,.55,Ls.z));\n"
" float sp=pow(nh,220.)*5.+pow(nh,36.)*.35;\n"
" vec3 col=mix(body,sky,fr)+sc*sp*sunUp;\n"
" float foam=smoothstep(.62,.90,hh+.35*(h0-.5));\n"
" col=mix(col,vec3(.92,.96,1.)*(.6+.4*clamp(Ls.z,0.,1.)),foam*.35*(1.-fd));\n"
" fcolor.rgb=col*.72;\n"
" fcolor.a=clamp(fcolor.a+fr*.4,0.,1.);\n"
"}\n";

static char *build3(const char *a, size_t na, const char *b, size_t nb, const char *c, size_t nc, const char *d, size_t nd) {
    char *o = (char *)malloc(na + nb + nc + nd + 1);
    if (!o) return NULL;
    memcpy(o, a, na); memcpy(o + na, b, nb); memcpy(o + na + nb, c, nc); memcpy(o + na + nb + nc, d, nd);
    o[na + nb + nc + nd] = 0;
    return o;
}

static char *patch_water_vs(const char *src) {
    const char *m = strstr(src, "void main");
    const char *a = strstr(src, "Out_WaterAlphaBlend =");
    if (!m || !a || a < m) return NULL;
    const char *semi = strchr(a, ';');
    if (!semi) return NULL;
    int need_sun = 1; (void)need_sun;
    /* [0..m) + DECL + [m..semi+1) + ASSIGN + [semi+1..] */
    size_t n1 = (size_t)(m - src), n2 = (size_t)(semi + 1 - m), n3 = strlen(src) - (size_t)(semi + 1 - src);
    size_t nd = strlen(WATER_VS_DECL), na = strlen(WATER_VS_ASSIGN);
    char *o = (char *)malloc(n1 + nd + n2 + na + n3 + 1);
    if (!o) return NULL;
    char *p = o;
    memcpy(p, src, n1); p += n1;
    memcpy(p, WATER_VS_DECL, nd); p += nd;
    memcpy(p, m, n2); p += n2;
    memcpy(p, WATER_VS_ASSIGN, na); p += na;
    memcpy(p, semi + 1, n3); p += n3;
    *p = 0;
    return o;
}

static char *patch_water_fs(const char *src) {
    const char *m = strstr(src, "void main");
    if (!m) return NULL;
    const char *u = strstr(m, "Out_WaterDetail");
    if (!u) return NULL;
    const char *st = NULL;
    for (const char *p = u; p > m && (u - p) < 40; p--) if (!strncmp(p, "float ", 6)) { st = p; break; }
    const char *e = strstr(u, "Out_Color.w);");
    if (!st || !e || (e - u) > 600) return NULL;
    const char *end = e + strlen("Out_Color.w);");
    const char *fog = strstr(src, "FogColor") ? "FogColor" : "vec3(.50,.62,.80)";
    size_t nA = strlen(WATER_FS_A), nF = strlen(fog), nB = strlen(WATER_FS_B), nD = strlen(WATER_FS_DECL);
    size_t n1 = (size_t)(m - src), n2 = (size_t)(st - m), n3 = strlen(end);
    char *o = (char *)malloc(n1 + nD + n2 + nA + nF + nB + n3 + 1);
    if (!o) return NULL;
    char *p = o;
    memcpy(p, src, n1); p += n1;
    memcpy(p, WATER_FS_DECL, nD); p += nD;
    memcpy(p, m, n2); p += n2;
    memcpy(p, WATER_FS_A, nA); p += nA;
    memcpy(p, fog, nF); p += nF;
    memcpy(p, WATER_FS_B, nB); p += nB;
    memcpy(p, end, n3); p += n3;
    *p = 0;
    (void)build3;
    return o;
}

static char *patch_water(const char *src) {
    if (!strstr(src, "Out_WaterDetail")) return NULL;
    int fs = strstr(src, "gl_FragColor") != NULL, vs = strstr(src, "gl_Position") != NULL;
    if (vs && !fs) return patch_water_vs(src);
    if (fs) return patch_water_fs(src);
    return NULL;
}

/* ------------------------------------------------------------------ GL KANCALARI */
typedef struct { GLuint id; char *orig; int replaced; } SRec;
typedef struct { GLuint id; GLuint sh[8]; int n; GLint loc_sun; } PRec;
#define MAX_SH 2048
#define MAX_PR 512
static SRec g_sh[MAX_SH]; static int g_nsh;
static PRec g_pr[MAX_PR]; static int g_npr;
static GLuint g_water_prog[8]; static GLint g_water_loc[8]; static int g_nwater;
static EGLContext g_water_ctx;
static float g_sun_last[3];

static SRec *sh_find(GLuint id) { for (int i = 0; i < g_nsh; i++) if (g_sh[i].id == id) return &g_sh[i]; return NULL; }
static SRec *sh_get(GLuint id) {
    SRec *r = sh_find(id);
    if (r) return r;
    if (g_nsh >= MAX_SH) return NULL;
    r = &g_sh[g_nsh++]; r->id = id; r->orig = NULL; r->replaced = 0;
    return r;
}
static PRec *pr_find(GLuint id) { for (int i = 0; i < g_npr; i++) if (g_pr[i].id == id) return &g_pr[i]; return NULL; }
static PRec *pr_get(GLuint id) {
    PRec *r = pr_find(id);
    if (r) return r;
    if (g_npr >= MAX_PR) return NULL;
    r = &g_pr[g_npr++]; r->id = id; r->n = 0; r->loc_sun = -1;
    return r;
}

static void hook_glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    if (g_cfg.water && count > 0 && string) {
        size_t total = 0;
        for (GLsizei i = 0; i < count; i++) total += (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
        char *src = (char *)malloc(total + 1);
        if (src) {
            size_t pos = 0;
            for (GLsizei i = 0; i < count; i++) {
                size_t l = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
                memcpy(src + pos, string[i], l); pos += l;
            }
            src[total] = 0;
            SRec *r = sh_get(shader);
            if (r) { free(r->orig); r->orig = NULL; r->replaced = 0; }
            char *np = r ? patch_water(src) : NULL;
            if (np) {
                const GLchar *ps = np;
                glShaderSource(shader, 1, &ps, NULL);
                free(np);
                r->orig = src; r->replaced = 1;          /* yedek icin orijinal metni sakla */
                return;
            }
            free(src);
        }
    }
    glShaderSource(shader, count, string, length);
}

static void shader_restore(SRec *r) {
    if (!r || !r->orig) return;
    const GLchar *o = r->orig;
    glShaderSource(r->id, 1, &o, NULL);
    glCompileShader(r->id);
    r->replaced = 0;
}

static void hook_glCompileShader(GLuint shader) {
    glCompileShader(shader);
    SRec *r = sh_find(shader);
    if (r && r->replaced) {
        GLint ok = 0; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[400] = {0}; glGetShaderInfoLog(shader, sizeof log - 1, NULL, log);
            LOGE("su shader'i derlenemedi, orijinale donuluyor: %s", log);
            shader_restore(r);
        }
    }
}

static void hook_glAttachShader(GLuint prog, GLuint shader) {
    glAttachShader(prog, shader);
    PRec *p = pr_get(prog);
    if (p && p->n < 8) {
        for (int i = 0; i < p->n; i++) if (p->sh[i] == shader) return;
        p->sh[p->n++] = shader;
    }
}

static void water_sun_update(int force);

static void hook_glLinkProgram(GLuint prog) {
    glLinkProgram(prog);
    PRec *pr = pr_find(prog);
    if (!pr) return;
    int any = 0;
    for (int i = 0; i < pr->n; i++) { SRec *s = sh_find(pr->sh[i]); if (s && s->replaced) any = 1; }
    if (!any) return;
    GLint ok = 0; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        LOGE("su programi baglanamadi, orijinale donuluyor");
        for (int i = 0; i < pr->n; i++) shader_restore(sh_find(pr->sh[i]));
        glLinkProgram(prog);
        return;
    }
    GLint loc = glGetUniformLocation(prog, "uSVSun");
    if (loc >= 0 && g_nwater < 8) {
        g_water_prog[g_nwater] = prog; g_water_loc[g_nwater] = loc; g_nwater++;
        g_water_ctx = eglGetCurrentContext();
        LOGI("gercekci su programi hazir (program %u)", prog);
        water_sun_update(1);
    }
}

static void water_sun_update(int force) {
    if (!g_nwater || eglGetCurrentContext() != g_water_ctx) return;
    float v[3] = {0.35f, 0.25f, 0.90f};
    if (g_sunvec) {
        float l = sqrtf(g_sunvec[0] * g_sunvec[0] + g_sunvec[1] * g_sunvec[1] + g_sunvec[2] * g_sunvec[2]);
        if (l > 0.1f) { v[0] = g_sunvec[0] / l; v[1] = g_sunvec[1] / l; v[2] = g_sunvec[2] / l; }
    }
    if (!force && fabsf(v[0] - g_sun_last[0]) + fabsf(v[1] - g_sun_last[1]) + fabsf(v[2] - g_sun_last[2]) < 0.004f) return;
    GLint prev = 0; glGetIntegerv(GL_CURRENT_PROGRAM, &prev);
    for (int i = 0; i < g_nwater; i++) { glUseProgram(g_water_prog[i]); glUniform3f(g_water_loc[i], v[0], v[1], v[2]); }
    glUseProgram((GLuint)prev);
    g_sun_last[0] = v[0]; g_sun_last[1] = v[1]; g_sun_last[2] = v[2];
}

/* anisotropik + trilinear doku filtresi */
#define GL_TEX_MAX_ANISO      0x84FE
#define GL_MAX_TEX_MAX_ANISO  0x84FF
static float g_max_aniso = -1.f;

static void aniso_probe(void) {
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    GLfloat m = 0.f;
    g_max_aniso = 0.f;
    if (ext && strstr(ext, "GL_EXT_texture_filter_anisotropic")) { glGetFloatv(GL_MAX_TEX_MAX_ANISO, &m); g_max_aniso = m; }
    LOGI("anisotropik filtre: en fazla %.0fx", (double)g_max_aniso);
}

static void hook_glTexParameteri(GLenum target, GLenum pname, GLint param) {
    if (target == GL_TEXTURE_2D && pname == GL_TEXTURE_MIN_FILTER && param == 0x2701) param = 0x2703;   /* trilinear */
    glTexParameteri(target, pname, param);
    if (g_cfg.aniso > 1.f && target == GL_TEXTURE_2D && pname == GL_TEXTURE_MIN_FILTER && param >= 0x2700) {
        if (g_max_aniso < 0.f) aniso_probe();
        if (g_max_aniso > 1.f) glTexParameterf(target, GL_TEX_MAX_ANISO, g_cfg.aniso < g_max_aniso ? g_cfg.aniso : g_max_aniso);
    }
}

/* ------------------------------------------------------------------ KORONA (lamba / trafik isigi) MESAFESI */
static int arm_imm(uint32_t v, uint32_t *out) {
    for (int r = 0; r < 16; r++) {
        uint32_t x = r ? ((v << (2 * r)) | (v >> (32 - 2 * r))) : v;
        if (x <= 255u) { *out = ((uint32_t)r << 8) | x; return 1; }
    }
    return 0;
}

static void install_corona_hook(int mult) {
    int k = mult >= 8 ? 3 : mult >= 4 ? 2 : mult >= 2 ? 1 : 0;
    if (!k) return;
    uintptr_t f = (uintptr_t)gsym(SYM_REGCORONA);
    if (!f) { LOGE("RegisterCorona bulunamadi"); return; }
    if (!(f & 1)) { LOGE("RegisterCorona Thumb degil, kanca atlandi"); return; }
    f &= ~(uintptr_t)1;
    if (f & 3) { LOGE("RegisterCorona 4 bayta hizali degil, kanca atlandi"); return; }
    static const uint8_t expect[8] = {0xf0, 0xb5, 0x03, 0xaf, 0x2d, 0xe9, 0x00, 0x0f};  /* push{r4-r7,lr}; add r7,sp,#12; push.w{r8-r11} */
    if (memcmp((const void *)f, expect, 8) != 0) { LOGE("RegisterCorona prologu beklenenden farkli, kanca atlandi"); return; }
    uint32_t imm;
    if (!arm_imm((uint32_t)k << 23, &imm)) return;

    uint8_t *page = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == (uint8_t *)MAP_FAILED) { LOGE("trampolin icin mmap basarisiz: %s", strerror(errno)); return; }
    /* trampolin (Thumb): yerinden alinan 8 bayt + ldr.w pc,[pc,#0] + donus adresi */
    memcpy(page, expect, 8);
    page[8] = 0xDF; page[9] = 0xF8; page[10] = 0x00; page[11] = 0xF0;
    uint32_t back = (uint32_t)(f + 8) | 1u;
    memcpy(page + 12, &back, 4);
    /* giris (ARM): farClip = yigin[sp+16]; ussu k kadar arttir (x2^k); orijinale devam */
    uint32_t e[7];
    e[0] = 0xE59DC010u;                    /* ldr ip,[sp,#16]        */
    e[1] = 0xE35C0000u;                    /* cmp ip,#0              */
    e[2] = 0x128CC000u | imm;              /* addne ip,ip,#(k<<23)   */
    e[3] = 0xE58DC010u;                    /* str ip,[sp,#16]        */
    e[4] = 0xE59FC000u;                    /* ldr ip,[pc,#0]         */
    e[5] = 0xE12FFF1Cu;                    /* bx ip                  */
    e[6] = (uint32_t)(uintptr_t)page | 1u; /* trampolin (Thumb)      */
    memcpy(page + 32, e, sizeof e);
    __builtin___clear_cache((char *)page, (char *)page + 64);

    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t p0 = f & ~(uintptr_t)(pg - 1);
    if (mprotect((void *)p0, (size_t)pg * 2, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) { LOGE("mprotect basarisiz: %s", strerror(errno)); return; }
    uint8_t patch[8] = {0xDF, 0xF8, 0x00, 0xF0, 0, 0, 0, 0};
    uint32_t entry = (uint32_t)(uintptr_t)(page + 32);   /* cift adres = ARM modu */
    memcpy(patch + 4, &entry, 4);
    memcpy((void *)f, patch, 8);
    mprotect((void *)p0, (size_t)pg * 2, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)f, (char *)f + 8);
    LOGI("korona mesafesi x%d kancasi takildi", 1 << k);
}

/* ------------------------------------------------------------------ PERIYODIK ISLER */
static void periodic(void) {
    g_tick++;
    if ((g_tick & 63u) == 1u) tc_tick();
    if ((g_tick & 15u) == 2u) water_sun_update(0);
}

/* ------------------------------------------------------------------ GOT KANCASI */
#ifdef __LP64__
typedef Elf64_Rela Rel_t;
#define R_SYM(i)  ELF64_R_SYM(i)
#define R_TYP(i)  ELF64_R_TYPE(i)
#define OK_TYPE(t) ((t) == 257 || (t) == 1025 || (t) == 1026)   /* ABS64, GLOB_DAT, JUMP_SLOT */
#define DT_RELX DT_RELA
#define DT_RELXSZ DT_RELASZ
#else
typedef Elf32_Rel Rel_t;
#define R_SYM(i)  ELF32_R_SYM(i)
#define R_TYP(i)  ELF32_R_TYPE(i)
#define OK_TYPE(t) ((t) == 2 || (t) == 21 || (t) == 22)         /* ABS32, GLOB_DAT, JUMP_SLOT */
#define DT_RELX DT_REL
#define DT_RELXSZ DT_RELSZ
#endif

typedef struct { const char *name; void *hook; int gta_only; } HookEnt;
static HookEnt g_hooks[] = {
    { "eglSwapBuffers",    (void *)hook_swap,           0 },
    { "glShaderSource",    (void *)hook_glShaderSource, 1 },
    { "glCompileShader",   (void *)hook_glCompileShader,1 },
    { "glAttachShader",    (void *)hook_glAttachShader, 1 },
    { "glLinkProgram",     (void *)hook_glLinkProgram,  1 },
    { "glTexParameteri",   (void *)hook_glTexParameteri,1 },
};
#define NHOOKS ((int)(sizeof g_hooks / sizeof g_hooks[0]))

static int mem_writable(uintptr_t addr) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512]; int res = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long s, e; char perms[8];
        if (sscanf(line, "%lx-%lx %7s", &s, &e, perms) == 3 && addr >= s && addr < e) { res = (perms[1] == 'w'); break; }
    }
    fclose(f);
    return res;
}

static int patch_slot(void **slot, void *hook) {
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t)slot & ~(uintptr_t)(pg - 1);
    int was_w = mem_writable((uintptr_t)slot);
    if (!was_w && mprotect((void *)page, (size_t)pg, PROT_READ | PROT_WRITE) != 0) return 0;
    *slot = hook;
    if (!was_w) mprotect((void *)page, (size_t)pg, PROT_READ);
    return 1;
}

static void scan_relocs(const Rel_t *rel, size_t bytes, uintptr_t bias, const ElfW(Sym) *symtab, const char *strtab,
                        const char *libname, int *count) {
    size_t n = bytes / sizeof(Rel_t);
    int is_gta = strstr(libname, "libGTASA") != NULL;
    for (size_t i = 0; i < n; i++) {
        if (!OK_TYPE(R_TYP(rel[i].r_info))) continue;
        size_t si = R_SYM(rel[i].r_info);
        if (!si) continue;
        const char *nm = strtab + symtab[si].st_name;
        for (int h = 0; h < NHOOKS; h++) {
            if (strcmp(nm, g_hooks[h].name) != 0) continue;
            if (g_hooks[h].gta_only && !is_gta) continue;
            void **slot = (void **)(bias + rel[i].r_offset);
            if (*slot == g_hooks[h].hook) continue;
            if (patch_slot(slot, g_hooks[h].hook)) { (*count)++; LOGI("GOT yamalandi: %s -> %s", nm, libname); }
        }
    }
}

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    int *count = (int *)data;
    const char *name = info->dlpi_name ? info->dlpi_name : "";
    if (!name[0] || strstr(name, "libEGL") || strstr(name, "libplugin_svibe") || strstr(name, "libGLES")) return 0;
    const ElfW(Dyn) *dyn = NULL;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) { dyn = (const ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr); break; }
    if (!dyn) return 0;
    uintptr_t bias = info->dlpi_addr;
    uintptr_t strtab = 0, symtab = 0, jmprel = 0, rel = 0; size_t pltrelsz = 0, relsz = 0;
#define FIX(p) ((p) < bias ? (p) + bias : (p))
    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
            case DT_STRTAB:   strtab = FIX(d->d_un.d_ptr); break;
            case DT_SYMTAB:   symtab = FIX(d->d_un.d_ptr); break;
            case DT_JMPREL:   jmprel = FIX(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
            case DT_RELX:     rel = FIX(d->d_un.d_ptr); break;
            case DT_RELXSZ:   relsz = d->d_un.d_val; break;
            default: break;
        }
    }
#undef FIX
    if (!strtab || !symtab) return 0;
    if (jmprel && pltrelsz) scan_relocs((const Rel_t *)jmprel, pltrelsz, bias, (const ElfW(Sym) *)symtab, (const char *)strtab, name, count);
    if (rel && relsz)       scan_relocs((const Rel_t *)rel, relsz, bias, (const ElfW(Sym) *)symtab, (const char *)strtab, name, count);
    return 0;
}

static int g_installed;

static void install(void) {
    if (g_installed) return;
    g_installed = 1;
    cfg_init_path();
    cfg_load();
    syms_init();
    void *h = dlopen("libEGL.so", RTLD_NOW);
    if (h) *(void **)(&g_real_swap) = dlsym(h, "eglSwapBuffers");
    if (!g_real_swap) { LOGE("eglSwapBuffers bulunamadi, eklenti devre disi"); return; }
    int count = 0;
    dl_iterate_phdr(phdr_cb, &count);
    if (count == 0) LOGE("hicbir kutuphanede kanca noktasi bulunamadi, eklenti calismayacak");
    else            LOGI("S-Vibe aktif, %d GOT girdisi yamalandi", count);
    if (g_cfg.corona > 1) install_corona_hook(g_cfg.corona);
    if (g_cfg.moon > 1.01f) {
        float *moon = (float *)gsym(SYM_MOON);
        if (moon && *moon > 0.f && *moon < 50.f) { *moon *= g_cfg.moon; LOGI("ay buyuklugu x%.1f", (double)g_cfg.moon); }
    }
}

/* Fastman92 plugin loader bunu cagirir */
EXPORT void OnPluginLoad(void) { install(); }

/* yedek: kutuphane yuklenince de dene */
__attribute__((constructor)) static void svibe_ctor(void) { install(); }
