// OpenGL 在 Reims 上是否加速、画得对：Reims 的加速器声明 IOGLBundleName = AppleMetalOpenGLRenderer，
// OpenGL 经它跑在 Reims 的 Metal 设备上。CGL 离屏上下文（不要窗口），回读校验：
//   core 4.1：清屏 (0.25,0.5,0.75,1)，满屏三角形写红，左半边 scissor 写绿，再计时一批小三角形绘制；
//   legacy 2.1：固定管线 glBegin/glEnd 画满屏两个三角形写蓝。
//   已知缺口单独报（gap），不算失败：线宽，Reims 宿主平台不转发 setLineWidth:（rt 只画 1 像素宽的线）。
// 用法：gl_check [绘制次数，缺省 20000]
// 编译：clang -O2 -DGL_SILENCE_DEPRECATION -framework OpenGL -o gl_check gl_check.c
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>

enum { W = 256, H = 256 };

static double now_ms(void) {
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static void list_renderers(void) {
  CGLRendererInfoObj info;
  GLint n = 0;
  if (CGLQueryRendererInfo(0xffffffff, &info, &n) != kCGLNoError) return;
  for (GLint i = 0; i < n; i++) {
    GLint id = 0, accel = 0, online = 0, vram = 0, major = 0;
    CGLDescribeRenderer(info, i, kCGLRPRendererID, &id);
    CGLDescribeRenderer(info, i, kCGLRPAccelerated, &accel);
    CGLDescribeRenderer(info, i, kCGLRPOnline, &online);
    CGLDescribeRenderer(info, i, kCGLRPVideoMemoryMegabytes, &vram);
    CGLDescribeRenderer(info, i, kCGLRPMajorGLVersion, &major);
    printf("renderer %d: id 0x%x accelerated %d online %d vram %d MB GL major %d\n", i, id, accel,
           online, vram, major);
  }
  CGLDestroyRendererInfo(info);
}

// profile 为 0 时是 legacy 上下文。
static CGLContextObj make_context(int profile) {
  CGLPixelFormatAttribute attrs[8];
  int a = 0;
  attrs[a++] = kCGLPFAAccelerated;
  attrs[a++] = kCGLPFANoRecovery;
  attrs[a++] = kCGLPFAAllowOfflineRenderers;
  if (profile) {
    attrs[a++] = kCGLPFAOpenGLProfile;
    attrs[a++] = (CGLPixelFormatAttribute)profile;
  }
  attrs[a] = 0;
  CGLPixelFormatObj pf = NULL;
  GLint npf = 0;
  CGLError e = CGLChoosePixelFormat(attrs, &pf, &npf);
  if (e != kCGLNoError || !pf) {
    printf("no accelerated pixel format (profile 0x%x): %s\n", profile, CGLErrorString(e));
    return NULL;
  }
  CGLContextObj ctx = NULL;
  e = CGLCreateContext(pf, NULL, &ctx);
  CGLDestroyPixelFormat(pf);
  if (e != kCGLNoError) {
    printf("CGLCreateContext: %s\n", CGLErrorString(e));
    return NULL;
  }
  CGLSetCurrentContext(ctx);
  GLint rid = 0;
  CGLGetParameter(ctx, kCGLCPCurrentRendererID, &rid);
  printf("context profile 0x%x: renderer id 0x%x\n  GL_VENDOR %s\n  GL_RENDERER %s\n  GL_VERSION %s\n",
         profile, rid, glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
  return ctx;
}

// 整幅里等于 want 的像素数（每通道允许差 1）。
static int count_color(const unsigned char *px, const unsigned char want[4]) {
  int n = 0;
  for (int i = 0; i < W * H; i++) {
    int same = 1;
    for (int c = 0; c < 4; c++)
      if (abs(px[i * 4 + c] - want[c]) > 1) same = 0;
    n += same;
  }
  return n;
}

// 一个 W×H 的 RGBA8 纹理做颜色附件的 FBO，绑定后返回。
static GLuint make_target(void) {
  GLuint tex, fbo;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  glGenFramebuffers(1, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    printf("FBO incomplete\n");
    exit(1);
  }
  glViewport(0, 0, W, H);
  return fbo;
}

// 回读，数出 [x0, x1) 列里不是 want 的像素（每通道允许差 1）。
static int wrong_in(const unsigned char *px, int x0, int x1, const unsigned char want[4]) {
  int bad = 0;
  for (int y = 0; y < H; y++)
    for (int x = x0; x < x1; x++) {
      const unsigned char *p = px + (y * W + x) * 4;
      for (int c = 0; c < 4; c++)
        if (abs(p[c] - want[c]) > 1) {
          bad++;
          break;
        }
    }
  return bad;
}

static unsigned char *read_back(void) {
  static unsigned char px[W * H * 4];
  glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
  return px;
}

static GLuint shader(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[2048];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    printf("shader compile failed: %s\n", log);
    exit(1);
  }
  return s;
}

static int core_check(int draws) {
  CGLContextObj ctx = make_context(kCGLOGLPVersion_GL4_Core);
  if (!ctx) return 1;
  make_target();
  const char *vs = "#version 410\n"
                   "layout(location = 0) in vec2 p;\n"
                   "uniform vec2 off;\n"
                   "uniform float scale;\n"
                   "void main() { gl_Position = vec4(p * scale + off, 0.0, 1.0); }\n";
  const char *fs = "#version 410\n"
                   "uniform vec4 color;\n"
                   "out vec4 o;\n"
                   "void main() { o = color; }\n";
  GLuint prog = glCreateProgram();
  glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
  glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
  glLinkProgram(prog);
  GLint ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    printf("program link failed\n");
    return 1;
  }
  glUseProgram(prog);
  GLint color = glGetUniformLocation(prog, "color"), off = glGetUniformLocation(prog, "off"),
        scale = glGetUniformLocation(prog, "scale");
  static const float tri[] = {-1, -1, 3, -1, -1, 3};
  GLuint vao, vbo;
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);

  glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  const unsigned char cleared[4] = {64, 128, 191, 255};
  int clear_bad = wrong_in(read_back(), 0, W, cleared);

  glUniform2f(off, 0, 0);
  glUniform1f(scale, 1);
  glUniform4f(color, 1, 0, 0, 1);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glEnable(GL_SCISSOR_TEST);
  glScissor(0, 0, W / 2, H);
  glUniform4f(color, 0, 1, 0, 1);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glDisable(GL_SCISSOR_TEST);
  const unsigned char red[4] = {255, 0, 0, 255}, green[4] = {0, 255, 0, 255};
  unsigned char *px = read_back();
  int left_bad = wrong_in(px, 0, W / 2, green), right_bad = wrong_in(px, W / 2, W, red);
  GLenum err = glGetError();
  printf("core: clear %d wrong, scissored green %d wrong, red %d wrong, glGetError 0x%x\n", clear_bad,
         left_bad, right_bad, err);

  // 计时：每次绘制换一个 uniform，画一个小三角形。
  glUniform1f(scale, 0.02f);
  glFinish();
  double t0 = now_ms();
  for (int i = 0; i < draws; i++) {
    glUniform2f(off, (i % 100) / 50.0f - 1.0f, ((i / 100) % 100) / 50.0f - 1.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
  }
  glFinish();
  double t = now_ms() - t0;
  printf("core: %d draws %.2f ms, %.2f us a draw\n", draws, t, t * 1000.0 / draws);
  CGLSetCurrentContext(NULL);
  CGLDestroyContext(ctx);
  return clear_bad || left_bad || right_bad || err;
}

// flat 着色的激发顶点：GL 缺省用最后一个顶点（GL_LAST_VERTEX_CONVENTION），Metal 与 Vulkan 缺省用第一个；
// Apple 的 GL 渲染器经 setProvokingVertexMode:（SPI）切换。满屏三角形三个顶点依次红、绿、蓝，缺省应全蓝，
// glProvokingVertex(GL_FIRST_VERTEX_CONVENTION) 后应全红。再测 glBlitFramebuffer 缩放拷贝。
static int core_flat_and_blit(void) {
  CGLContextObj ctx = make_context(kCGLOGLPVersion_GL4_Core);
  if (!ctx) return 1;
  make_target();
  const char *vs = "#version 410\n"
                   "layout(location = 0) in vec2 p;\n"
                   "layout(location = 1) in vec4 col;\n"
                   "flat out vec4 c;\n"
                   "void main() { c = col; gl_Position = vec4(p, 0.0, 1.0); }\n";
  const char *fs = "#version 410\n"
                   "flat in vec4 c;\n"
                   "out vec4 o;\n"
                   "void main() { o = c; }\n";
  GLuint prog = glCreateProgram();
  glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
  glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
  glLinkProgram(prog);
  glUseProgram(prog);
  static const float v[] = {-1, -1, 1, 0, 0, 1, 3, -1, 0, 1, 0, 1, -1, 3, 0, 0, 1, 1};
  GLuint vao, vbo;
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 24, 0);
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 24, (void *)8);
  const unsigned char red[4] = {255, 0, 0, 255}, blue[4] = {0, 0, 255, 255},
                      green[4] = {0, 255, 0, 255};
  GLint mode = 0;
  glGetIntegerv(GL_PROVOKING_VERTEX, &mode);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  unsigned char *px = read_back();
  int last_blue = count_color(px, blue), last_red = count_color(px, red);
  glProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  px = read_back();
  int first_red = count_color(px, red), first_blue = count_color(px, blue);
  printf("core flat: GL_PROVOKING_VERTEX 0x%x; last-vertex convention %d blue %d red of %d (want "
         "all blue); first-vertex convention %d red %d blue (want all red)\n",
         mode, last_blue, last_red, W * H, first_red, first_blue);
  int bad = last_blue != W * H || first_red != W * H;

  // glBlitFramebuffer：整幅清绿的 W×H 缩到另一个 W/2×H/2 的 FBO。
  GLuint src = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, (GLint *)&src);
  glClearColor(0, 1, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  GLuint tex, dst;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W / 2, H / 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  glGenFramebuffers(1, &dst);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
  glBlitFramebuffer(0, 0, W, H, 0, 0, W / 2, H / 2, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, dst);
  static unsigned char small[W / 2 * H / 2 * 4];
  glReadPixels(0, 0, W / 2, H / 2, GL_RGBA, GL_UNSIGNED_BYTE, small);
  int blit_bad = 0;
  for (int i = 0; i < W / 2 * H / 2; i++)
    for (int c = 0; c < 4; c++)
      if (abs(small[i * 4 + c] - green[c]) > 1) {
        blit_bad++;
        break;
      }
  GLenum err = glGetError();
  printf("core blit: %d of %d wrong, glGetError 0x%x\n", blit_bad, W / 2 * H / 2, err);
  CGLSetCurrentContext(NULL);
  CGLDestroyContext(ctx);
  return bad || blit_bad || err;
}

// legacy 上下文的 gl3.h 声明里没有固定管线函数，这里自己声明（OpenGL.framework 照样导出）。
extern void glShadeModel(GLenum mode);
extern void glWindowPos2i(GLint x, GLint y);
extern void glDrawPixels(GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels);
#define GL_FLAT 0x1D00
extern void glBegin(GLenum mode);
extern void glEnd(void);
extern void glVertex2f(GLfloat x, GLfloat y);
extern void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a);

// 已知缺口的个数（见文件头），由各检查累加。
static int gaps;

static int legacy_check(void) {
  CGLContextObj ctx = make_context(0);
  if (!ctx) return 1;
  make_target();
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  glColor4f(0, 0, 1, 1);
  glBegin(GL_TRIANGLES);
  glVertex2f(-1, -1);
  glVertex2f(1, -1);
  glVertex2f(1, 1);
  glVertex2f(-1, -1);
  glVertex2f(1, 1);
  glVertex2f(-1, 1);
  glEnd();
  const unsigned char blue[4] = {0, 0, 255, 255};
  int bad = wrong_in(read_back(), 0, W, blue);
  GLenum err = glGetError();
  printf("legacy: fixed-function blue %d wrong, glGetError 0x%x\n", bad, err);

  // GL_FLAT：三个顶点依次红、绿、蓝，应全蓝（最后一个顶点）。
  const unsigned char red[4] = {255, 0, 0, 255}, white[4] = {255, 255, 255, 255},
                      magenta[4] = {255, 0, 255, 255};
  glShadeModel(GL_FLAT);
  glBegin(GL_TRIANGLES);
  glColor4f(1, 0, 0, 1);
  glVertex2f(-1, -1);
  glColor4f(0, 1, 0, 1);
  glVertex2f(3, -1);
  glColor4f(0, 0, 1, 1);
  glVertex2f(-1, 3);
  glEnd();
  unsigned char *px = read_back();
  int flat_blue = count_color(px, blue), flat_red = count_color(px, red);
  printf("legacy flat: %d blue %d red of %d (want all blue)\n", flat_blue, flat_red, W * H);
  bad |= flat_blue != W * H;

  // glPointSize(8)：中心一个点应盖 8×8 = 64 像素。
  glClear(GL_COLOR_BUFFER_BIT);
  glColor4f(1, 1, 1, 1);
  glPointSize(8);
  glBegin(GL_POINTS);
  glVertex2f(0, 0);
  glEnd();
  int point = count_color(read_back(), white);
  printf("legacy point size 8: %d pixels (want 64)\n", point);
  bad |= point != 64;

  // 线宽：横穿中线的一条线，数中间一列被盖的行数。
  GLfloat range[2] = {0, 0};
  glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, range);
  glClear(GL_COLOR_BUFFER_BIT);
  glLineWidth(5);
  glBegin(GL_LINES);
  glVertex2f(-1, 0.002f);
  glVertex2f(1, 0.002f);
  glEnd();
  glLineWidth(1);
  px = read_back();
  int rows = 0;
  for (int y = 0; y < H; y++) rows += px[(y * W + W / 2) * 4] > 128;
  int want_rows = range[1] >= 5 ? 5 : 1;
  printf("legacy line width 5: %d rows (aliased range %.0f..%.0f; want %d)%s\n", rows, range[0],
         range[1], want_rows, rows != want_rows ? " gap" : "");
  gaps += rows != want_rows;

  // glDrawPixels：窗口坐标 (10, 10) 起 16×16 品红。
  static unsigned char block[16 * 16 * 4];
  for (int i = 0; i < 16 * 16; i++) {
    block[i * 4] = 255, block[i * 4 + 1] = 0, block[i * 4 + 2] = 255, block[i * 4 + 3] = 255;
  }
  glClear(GL_COLOR_BUFFER_BIT);
  glWindowPos2i(10, 10);
  glDrawPixels(16, 16, GL_RGBA, GL_UNSIGNED_BYTE, block);
  px = read_back();
  int drawn = count_color(px, magenta), at = 1;
  for (int y = 10; y < 26; y++)
    for (int x = 10; x < 26; x++)
      if (px[(y * W + x) * 4 + 1] > 1 || px[(y * W + x) * 4] < 254) at = 0;
  err = glGetError();
  printf("legacy glDrawPixels: %d magenta pixels (want 256), in place %d, glGetError 0x%x\n", drawn,
         at, err);
  bad |= drawn != 256 || !at || err;
  CGLSetCurrentContext(NULL);
  CGLDestroyContext(ctx);
  return bad || err;
}

int main(int argc, char **argv) {
  int draws = argc > 1 ? atoi(argv[1]) : 20000;
  list_renderers();
  int core = core_check(draws);
  int flat = core_flat_and_blit();
  int legacy = legacy_check();
  if (core || flat || legacy)
    printf("FAILED\n");
  else
    printf("ok%s\n", gaps ? " (known gaps: line width)" : "");
  return core || flat || legacy;
}
