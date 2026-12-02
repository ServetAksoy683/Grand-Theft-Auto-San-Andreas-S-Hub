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
    if (!name) return;
    if (!strcmp(name, "vivid")) {
        c->bloom = 0.80f; c->sat = 1.45f; c->contrast = 1.18f; c->tint = 0.80f; c->sharpen = 0.60f; c->grain = 0.02f;
    } else if (!strcmp(name, "realistic")) {
        c->bloom = 0.30f; c->sat = 1.05f; c->contrast = 1.05f; c->tint = 0.30f; c->vignette = 0.30f;
        c->grain = 0.020f; c->sharpen = 0.35f; c->filmic = 0.75f;
    } else if (!strcmp(name, "off")) {
        c->enabled = 0;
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
"#suny=0.85\n";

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
    GLint  uC_scene, uC_bloom, uC_texel, uC_A, uC_B, uC_C, uC_sun;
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

static void process(EGLDisplay dpy, EGLSurface surf) {
    EGLContext ctx = eglGetCurrentContext();
    if (ctx == EGL_NO_CONTEXT || eglGetCurrentSurface(EGL_DRAW) != surf) return;
    EGLint w = 0, h = 0;
    if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &w) || !eglQuerySurface(dpy, surf, EGL_HEIGHT, &h) || w < 64 || h < 64) return;

    if ((g_frame++ & 127) == 0) cfg_poll();
    if (!g_cfg.enabled) return;

    Res *r = &g_res;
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
        glUniform1f(r->uBr_thresh, g_cfg.thresh);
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
    glUniform4f(r->uC_A, doBloom ? g_cfg.bloom : 0.f, g_cfg.sharpen, g_cfg.vignette, g_cfg.grain);
    glUniform4f(r->uC_B, g_cfg.sat, g_cfg.contrast, g_cfg.exposure, g_cfg.fxaa ? 1.f : 0.f);
    glUniform4f(r->uC_C, g_cfg.tint, (float)(g_frame & 255) * 1.37f, doBloom ? g_cfg.rays : 0.f, g_cfg.filmic);
    glUniform2f(r->uC_sun, g_cfg.sunx, g_cfg.suny);
    draw_quad(r);

    state_restore(&st);
}

static EGLBoolean hook_swap(EGLDisplay dpy, EGLSurface surf) {
    if (!g_busy) { g_busy = 1; process(dpy, surf); g_busy = 0; }
    return g_real_swap(dpy, surf);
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

static int patch_slot(void **slot) {
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t)slot & ~(uintptr_t)(pg - 1);
    int was_w = mem_writable((uintptr_t)slot);
    if (!was_w && mprotect((void *)page, (size_t)pg, PROT_READ | PROT_WRITE) != 0) return 0;
    *slot = (void *)hook_swap;
    if (!was_w) mprotect((void *)page, (size_t)pg, PROT_READ);
    return 1;
}

static void scan_relocs(const Rel_t *rel, size_t bytes, uintptr_t bias, const ElfW(Sym) *symtab, const char *strtab,
                        const char *libname, int *count) {
    size_t n = bytes / sizeof(Rel_t);
    for (size_t i = 0; i < n; i++) {
        if (!OK_TYPE(R_TYP(rel[i].r_info))) continue;
        size_t si = R_SYM(rel[i].r_info);
        if (!si) continue;
        const char *nm = strtab + symtab[si].st_name;
        if (strcmp(nm, "eglSwapBuffers") != 0) continue;
        void **slot = (void **)(bias + rel[i].r_offset);
        if (*slot == (void *)hook_swap) continue;
        if (patch_slot(slot)) { (*count)++; LOGI("GOT yamalandi: %s", libname); }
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
    void *h = dlopen("libEGL.so", RTLD_NOW);
    if (h) *(void **)(&g_real_swap) = dlsym(h, "eglSwapBuffers");
    if (!g_real_swap) { LOGE("eglSwapBuffers bulunamadi, eklenti devre disi"); return; }
    int count = 0;
    dl_iterate_phdr(phdr_cb, &count);
    if (count == 0) LOGE("hicbir kutuphanede eglSwapBuffers GOT girdisi bulunamadi, efekt calismayacak");
    else            LOGI("S-Vibe aktif, %d GOT girdisi yamalandi", count);
}

/* Fastman92 plugin loader bunu cagirir */
EXPORT void OnPluginLoad(void) { install(); }

/* yedek: kutuphane yuklenince de dene */
__attribute__((constructor)) static void svibe_ctor(void) { install(); }
