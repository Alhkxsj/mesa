#define _POSIX_C_SOURCE 200809L
#include <epoxy/glx.h>

#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static char reason[4096];
static int version, glsl;
static bool sm5, gather, sample_shading, ssbo;

static bool
fail(const char *fmt, ...)
{
   if (!reason[0]) {
      va_list args;
      va_start(args, fmt);
      vsnprintf(reason, sizeof(reason), fmt, args);
      va_end(args);
   }
   return false;
}

static bool
check_gl(const char *where)
{
   GLenum error = glGetError();
   if (error == GL_NO_ERROR)
      return true;
   for (int i = 0; i < 16; ++i) {
      if (glGetError() == GL_NO_ERROR)
         break;
   }
   return fail("%s (GL error 0x%04x)", where, error);
}

struct offscreen {
   Display *display;
   GLXContext context;
   GLXDrawable drawable;
   Window window;
   Colormap colormap;
};

static int x_error;

static int
record_x_error(Display *display, XErrorEvent *event)
{
   (void)display;
   x_error = event->error_code;
   return 0;
}

static void
release_drawable(struct offscreen *s)
{
   Display *d = s->display;
   if (s->context) {
      if (glXGetCurrentContext() == s->context)
         glXMakeContextCurrent(d, None, None, NULL);
      glXDestroyContext(d, s->context);
   }
   if (s->window) {
      if (s->drawable)
         glXDestroyWindow(d, s->drawable);
      XDestroyWindow(d, s->window);
   } else if (s->drawable) {
      glXDestroyPbuffer(d, s->drawable);
   }
   if (s->colormap)
      XFreeColormap(d, s->colormap);
   XSync(d, False);
   *s = (struct offscreen){.display = d};
}

static bool
try_drawable(struct offscreen *s, GLXFBConfig config, bool pbuffer)
{
   Display *d = s->display;
   x_error = 0;
   if (pbuffer) {
      const int attrs[] = {GLX_PBUFFER_WIDTH, 16, GLX_PBUFFER_HEIGHT, 16, None};
      s->drawable = glXCreatePbuffer(d, config, attrs);
   } else {
      XVisualInfo *vi = glXGetVisualFromFBConfig(d, config);
      if (!vi)
         return false;
      Window root = RootWindow(d, vi->screen);
      s->colormap = XCreateColormap(d, root, vi->visual, AllocNone);
      XSetWindowAttributes attrs = {.colormap = s->colormap, .border_pixel = 0};
      s->window = XCreateWindow(d, root, 0, 0, 16, 16, 0, vi->depth,
                                InputOutput, vi->visual, CWColormap | CWBorderPixel,
                                &attrs);
      XFree(vi);
      if (s->window)
         s->drawable = glXCreateWindow(d, config, s->window, NULL);
   }
   XSync(d, False);
   if (x_error || !s->drawable)
      return false;

   const int ctx_attrs[] = {
      GLX_CONTEXT_MAJOR_VERSION_ARB, 3, GLX_CONTEXT_MINOR_VERSION_ARB, 3,
      GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None
   };
   s->context = glXCreateContextAttribsARB(d, config, NULL, True, ctx_attrs);
   XSync(d, False);
   if (x_error || !s->context)
      return false;
   Bool current = glXMakeContextCurrent(d, s->drawable, s->drawable, s->context);
   XSync(d, False);
   return current && !x_error;
}

static bool
init_glx(struct offscreen *s)
{
   Display *d = s->display = XOpenDisplay(NULL);
   if (!d)
      return fail("cannot open X display '%s'", XDisplayName(NULL));
   int screen = DefaultScreen(d);
   if (!epoxy_has_glx(d) || epoxy_glx_version(d, screen) < 13 ||
       !epoxy_has_glx_extension(d, screen, "GLX_ARB_create_context") ||
       !epoxy_has_glx_extension(d, screen, "GLX_ARB_create_context_profile"))
      return fail("GLX 1.3 and ARB core context creation required");

   XSync(d, False);
   XErrorHandler previous = XSetErrorHandler(record_x_error);
   bool ready = false;
   for (int pass = 0; pass < 2 && !ready; ++pass) {
      const int attrs[] = {
         GLX_DRAWABLE_TYPE, pass ? GLX_WINDOW_BIT : GLX_PBUFFER_BIT,
         GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
         GLX_BLUE_SIZE, 8, None
      };
      int count = 0;
      GLXFBConfig *configs = glXChooseFBConfig(d, screen, attrs, &count);
      for (int i = 0; configs && i < count; ++i) {
         if (try_drawable(s, configs[i], !pass)) {
            ready = true;
            break;
         }
         release_drawable(s);
      }
      XFree(configs);
   }
   XSetErrorHandler(previous);
   if (!ready)
      return fail("GLX 3.3 core context failed with pbuffer and hidden window (X error %d)",
                  x_error);

   const char *renderer = (const char *)glGetString(GL_RENDERER);
   const char *gl_version = (const char *)glGetString(GL_VERSION);
   const char *shading = (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION);
   if (!renderer || !gl_version || !shading)
      return fail("missing GL renderer or version string");
   printf("GLX drawable = %s\n", s->window ? "hidden window" : "pbuffer");
   printf("GL_RENDERER = %s\nGL_VERSION = %s\nGL_SHADING_LANGUAGE_VERSION = %s\n",
          renderer, gl_version, shading);
   GLint count = 0, profile = 0;
   glGetIntegerv(GL_NUM_EXTENSIONS, &count);
   printf("GL_EXTENSIONS (%d) =", count);
   for (int i = 0; i < count; ++i)
      printf(" %s", glGetStringi(GL_EXTENSIONS, i));
   putchar('\n');

   glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
   version = epoxy_gl_version();
   glsl = epoxy_glsl_version();
   if (!(profile & GL_CONTEXT_CORE_PROFILE_BIT) || version < 33 || glsl < 330)
      return fail("OpenGL 3.3 core and GLSL 330 required");
   const char *expected = getenv("STAGE3A_RENDERER");
   if (expected && !strstr(renderer, expected))
      return fail("expected renderer containing '%s', got '%s'", expected, renderer);

   sm5 = version >= 40 || epoxy_has_gl_extension("GL_ARB_gpu_shader5");
   gather = version >= 40 || epoxy_has_gl_extension("GL_ARB_texture_gather");
   sample_shading = version >= 40 || epoxy_has_gl_extension("GL_ARB_sample_shading");
   ssbo = version >= 43 || epoxy_has_gl_extension("GL_ARB_shader_storage_buffer_object");
   glDisable(GL_DITHER);
   return check_gl("context setup");
}

enum feature {
   SM5 = 1, GATHER = 2, SAMPLE_SHADING = 4, SSBO = 8
};

static const char fullscreen_vs[] =
   "void main() {\n"
   "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
   "   gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0);\n"
   "}\n";

static bool
attach(GLuint program, GLenum stage, const char *header, const char *body)
{
   GLuint shader = glCreateShader(stage);
   if (!shader)
      return fail("glCreateShader failed");
   const char *source[] = {header, body};
   glShaderSource(shader, 2, source, NULL);
   glCompileShader(shader);
   GLint ok = 0;
   glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
   if (ok) {
      glAttachShader(program, shader);
   } else {
      char log[3072] = {0};
      glGetShaderInfoLog(shader, sizeof(log), NULL, log);
      fail("%s shader compilation failed: %s",
           stage == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
   }
   glDeleteShader(shader);
   return ok;
}

static GLuint
make_program(const char *vs, const char *fs, unsigned features, const char *capture)
{
   int level = (features & SSBO) && glsl >= 430 ? 430 :
               features && glsl >= 400 ? 400 : 330;
   char header[512];
   snprintf(header, sizeof(header), "#version %d core\n%s%s%s%s%s%s",
            level,
            (features & SM5) && level < 400 ?
               "#extension GL_ARB_gpu_shader5 : require\n" : "",
            (features & GATHER) && level < 400 ?
               "#extension GL_ARB_texture_gather : require\n" : "",
            (features & SAMPLE_SHADING) && level < 400 ?
               "#extension GL_ARB_sample_shading : require\n" : "",
            (features & SSBO) && level < 430 ?
               "#extension GL_ARB_shader_storage_buffer_object : require\n" : "",
            (features & SM5) ? "#define USE_SM5 1\n" : "",
            (features & SSBO) ? "#define USE_SSBO 1\n" : "");

   GLuint program = glCreateProgram();
   if (!program) {
      fail("glCreateProgram failed");
      return 0;
   }
   if (!attach(program, GL_VERTEX_SHADER, header, vs) ||
       !attach(program, GL_FRAGMENT_SHADER, header, fs)) {
      glDeleteProgram(program);
      return 0;
   }
   if (capture)
      glTransformFeedbackVaryings(program, 1, &capture, GL_INTERLEAVED_ATTRIBS);
   glLinkProgram(program);
   GLint ok = 0;
   glGetProgramiv(program, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[3072] = {0};
      glGetProgramInfoLog(program, sizeof(log), NULL, log);
      fail("program link failed: %s", log);
      glDeleteProgram(program);
      return 0;
   }
   return program;
}

static GLint
uniform(GLuint program, const char *name)
{
   GLint location = glGetUniformLocation(program, name);
   if (location < 0)
      fail("missing active uniform %s", name);
   return location;
}

struct target {
   GLuint fbo, color;
};

static bool
complete(void)
{
   GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   return status == GL_FRAMEBUFFER_COMPLETE ||
          fail("incomplete framebuffer (0x%04x)", status);
}

static bool
create_target(struct target *t, GLenum format, int width, int height)
{
   glGenFramebuffers(1, &t->fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
   glGenRenderbuffers(1, &t->color);
   glBindRenderbuffer(GL_RENDERBUFFER, t->color);
   glRenderbufferStorage(GL_RENDERBUFFER, format, width, height);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                             t->color);
   glViewport(0, 0, width, height);
   glClearColor(0, 0, 0, 0);
   if (!complete())
      return false;
   glClear(GL_COLOR_BUFFER_BIT);
   return check_gl("render target setup");
}

static void
destroy_target(struct target *t)
{
   glDeleteFramebuffers(1, &t->fbo);
   glDeleteRenderbuffers(1, &t->color);
}

static void
upload_texture(GLuint texture, GLint format, int w, int h, GLenum channels,
               GLenum type, const void *data)
{
   glBindTexture(GL_TEXTURE_2D, texture);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, channels, type, data);
}

typedef uint8_t rgba[4];

static const rgba palette[] = {
   {255, 0, 255, 255}, {0, 255, 255, 255}, {255, 0, 0, 255},
   {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}
};

static bool
pixel_equal(const char *test, int index, int x, const rgba got, const rgba want)
{
   return !memcmp(got, want, sizeof(rgba)) ||
          fail("%s index %d pixel %d got (%u,%u,%u,%u), expected (%u,%u,%u,%u)",
               test, index, x, got[0], got[1], got[2], got[3],
               want[0], want[1], want[2], want[3]);
}

static const char sampler_fs[] =
   "uniform sampler2D trapTex[2];\n"
   "uniform sampler2D tex[4];\n"
   "uniform sampler2D other[4];\n"
   "uniform int idx, bank;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   vec2 uv = vec2(0.5);\n"
   "   if (bank == 2) {\n"
   "      result = idx == 0 ? textureLod(trapTex[0], uv, 0.0)\n"
   "                        : textureLod(trapTex[1], uv, 0.0);\n"
   "      return;\n"
   "   }\n"
   "   bool second = bank == 1 || (bank == 3 && gl_FragCoord.x >= 2.0);\n"
   "#ifdef USE_SM5\n"
   "   if (second) result = textureLod(other[idx], uv, 0.0);\n"
   "   else result = textureLod(tex[idx], uv, 0.0);\n"
   "#else\n"
   "   switch (idx) {\n"
   "   case 0: result = second ? textureLod(other[0], uv, 0.0)\n"
   "                           : textureLod(tex[0], uv, 0.0); break;\n"
   "   case 1: result = second ? textureLod(other[1], uv, 0.0)\n"
   "                           : textureLod(tex[1], uv, 0.0); break;\n"
   "   case 2: result = second ? textureLod(other[2], uv, 0.0)\n"
   "                           : textureLod(tex[2], uv, 0.0); break;\n"
   "   default: result = second ? textureLod(other[3], uv, 0.0)\n"
   "                            : textureLod(tex[3], uv, 0.0); break;\n"
   "   }\n"
   "#endif\n"
   "}\n";

static bool
check_samplers(bool dynamic)
{
   const GLint units[][4] = {{2, 3, 4, 5}, {3, 4, 5, 2}, {0, 1}};
   GLuint p = make_program(fullscreen_vs, sampler_fs, dynamic ? SM5 : 0, NULL);
   if (!p)
      return false;
   glUseProgram(p);
   glUniform1iv(uniform(p, "tex[0]"), 4, units[0]);
   glUniform1iv(uniform(p, "other[0]"), 4, units[1]);
   glUniform1iv(uniform(p, "trapTex[0]"), 2, units[2]);
   GLint bank = uniform(p, "bank"), idx = uniform(p, "idx");
   bool ok = !reason[0] && check_gl("sampler uniforms");

   for (int b = 0; ok && b < 4; ++b) {
      glUniform1i(bank, b);
      for (int i = 0; ok && i < (b == 2 ? 2 : 4); ++i) {
         rgba pixels[4];
         glUniform1i(idx, i);
         glClear(GL_COLOR_BUFFER_BIT);
         glDrawArrays(GL_TRIANGLES, 0, 3);
         glReadPixels(0, 0, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
         ok = check_gl("sampler draw/read");
         for (int x = 0; ok && x < 4; ++x) {
            int array = b == 3 ? x >= 2 : b;
            char label[64];
            snprintf(label, sizeof(label), "%s sampler bank %d unit %d",
                     dynamic ? "dynamic" : "switch", b, units[array][i]);
            ok = pixel_equal(label, i, x, pixels[x], palette[units[array][i]]);
         }
      }
   }
   glUseProgram(0);
   glDeleteProgram(p);
   return ok;
}

static bool
dynamic_sampler_nonzero_base(void)
{
   struct target target = {0};
   GLuint textures[6] = {0};
   glGenTextures(6, textures);
   for (int i = 0; i < 6; ++i) {
      glActiveTexture(GL_TEXTURE0 + i);
      upload_texture(textures[i], GL_RGBA8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                     palette[i]);
   }
   glActiveTexture(GL_TEXTURE0);
   printf("  sampler units 2,3,4,5 and 3,4,5,2 (switch%s)\n",
          sm5 ? " + dynamically uniform" : "");
   bool ok = create_target(&target, GL_RGBA8, 4, 1) && check_samplers(false);
   if (ok && sm5)
      ok = check_samplers(true);
   if (!sm5)
      puts("  [SKIP] dynamic sampler indexing requires GL 4.0 or GL_ARB_gpu_shader5");
   glDeleteTextures(6, textures);
   destroy_target(&target);
   return ok;
}

static const char ubo_fs[] =
   "layout(std140) uniform Trap { vec4 color; } t[2];\n"
   "layout(std140) uniform Block { vec4 color; } u[4];\n"
   "uniform int idx;\n"
   "uniform vec2 viewportOrigin;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   vec2 local = gl_FragCoord.xy - viewportOrigin;\n"
   "   if (local.x < 1.0 && local.y < 1.0) {\n"
   "      result = vec4(1.0);\n"
   "   } else if (idx == -2) result = t[0].color;\n"
   "   else if (idx == -1) result = t[1].color;\n"
   "   else {\n"
   "#ifdef USE_SM5\n"
   "      result = u[idx].color;\n"
   "#else\n"
   "      switch (idx) {\n"
   "      case 0: result = u[0].color; break;\n"
   "      case 1: result = u[1].color; break;\n"
   "      case 2: result = u[2].color; break;\n"
   "      default: result = u[3].color; break;\n"
   "      }\n"
   "#endif\n"
   "   }\n"
   "}\n";

static bool
check_blocks(bool dynamic)
{
   GLuint p = make_program(fullscreen_vs, ubo_fs, dynamic ? SM5 : 0, NULL);
   if (!p)
      return false;
   glUseProgram(p);
   for (int i = 0; i < 6; ++i) {
      char name[32];
      snprintf(name, sizeof(name), "%s[%d]", i < 2 ? "Trap" : "Block",
               i < 2 ? i : i - 2);
      GLuint block = glGetUniformBlockIndex(p, name);
      if (block == GL_INVALID_INDEX) {
         fail("missing active block %s", name);
         break;
      }
      glUniformBlockBinding(p, block, i);
   }
   GLint idx = uniform(p, "idx");
   GLint origin = uniform(p, "viewportOrigin");
   bool ok = !reason[0] && check_gl("UBO setup");
   for (int i = 0; ok && i < 6; ++i) {
      rgba pixels[2];
      int x = i % 2, y = i / 2;
      glViewport(x, y, 2, 1);
      glUniform2f(origin, x, y);
      glUniform1i(idx, i - 2);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glReadPixels(x, y, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
      ok = check_gl("UBO draw/read") &&
           pixel_equal("viewport", i, 0, pixels[0], (rgba){255, 255, 255, 255}) &&
           pixel_equal(dynamic ? "dynamic UBO binding" : "switch UBO binding",
                       i, 1, pixels[1], palette[i]);
   }
   glUseProgram(0);
   glDeleteProgram(p);
   return ok;
}

static bool
dynamic_ubo_nonzero_base(void)
{
   struct target target = {0};
   GLuint buffers[6] = {0};
   glGenBuffers(6, buffers);
   for (int i = 0; i < 6; ++i) {
      float color[4];
      for (int c = 0; c < 4; ++c)
         color[c] = palette[i][c] / 255.0f;
      glBindBuffer(GL_UNIFORM_BUFFER, buffers[i]);
      glBufferData(GL_UNIFORM_BUFFER, sizeof(color), color, GL_STATIC_DRAW);
      glBindBufferBase(GL_UNIFORM_BUFFER, i, buffers[i]);
   }
   printf("  std140 bindings 2..5 (switch%s)\n",
          sm5 ? " + dynamically uniform" : "");
   bool ok = create_target(&target, GL_RGBA8, 3, 3) && check_blocks(false);
   if (ok && sm5)
      ok = check_blocks(true);
   if (!sm5)
      puts("  [SKIP] dynamic block indexing requires GL 4.0 or GL_ARB_gpu_shader5");
   glDeleteBuffers(6, buffers);
   destroy_target(&target);
   return ok;
}

enum { VECTORS = 128, OPS = 5 };

static const char precision_fs[] =
   "uniform sampler2D inputs;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   vec4 v = texelFetch(inputs, ivec2(int(gl_FragCoord.x), 0), 0);\n"
   "   float a = v.x, b = v.y, x = v.z, y = v.w, c = v.z;\n"
   "   float r;\n"
   "   switch (int(gl_FragCoord.y)) {\n"
   "   case 0: r = a / b; break;\n"
   "   case 1: r = sqrt(x); break;\n"
   "   case 2: r = inversesqrt(x); break;\n"
   "   case 3: r = pow(x, y); break;\n"
   "   default:\n"
   "#ifdef USE_SM5\n"
   "      { precise float s = fma(a, b, c); r = s; }\n"
   "#else\n"
   "      r = a * b + c;\n"
   "#endif\n"
   "      break;\n"
   "   }\n"
   "   result = vec4(r);\n"
   "}\n";

static void
make_vectors(float v[VECTORS][4])
{
   for (int i = 0; i < VECTORS; ++i) {
      int ea = (i * 43) % 121 - 60;
      int eb = (i * 71) % 121 - 60;
      int ex = i < 64 ? i % 7 - 3 : (i * 37) % 241 - 120;
      v[i][0] = ldexpf(1.0f + (i * 967 % 4093) / 4093.0f, ea);
      v[i][1] = ldexpf(1.0f + (i * 313 % 2039) / 2039.0f, eb);
      v[i][2] = ldexpf(1.0f + (i * 757 % 4091) / 4091.0f, ex);
      v[i][3] = (0.125f + (i * 13 % 47) / 16.0f) /
                (i < 64 ? 1.0f : 1.0f + abs(ex) / 3.0f);
   }
   const float boundary[][4] = {
      {1, 3, 1, 1}, {0x1.fffffep+60f, 0x1p-60f, 0x1p+120f, 0.5f},
      {0x1p-60f, 0x1.fffffep+60f, 0x1p-120f, 0.5f},
      {0x1.000002p+0f, 0x1.fffffep-1f, 0x1p-24f, 0.25f},
      {0x1.fffffep-1f, 0x1.fffffep-1f, 0x1.fffffep-1f, 2},
      {0.1f, 0.7f, 0.3f, 0.7f}, {17.0f, 11.0f, 2.0f, 3.5f}
   };
   memcpy(v, boundary, sizeof(boundary));
}

static int32_t
float_rank(float value)
{
   uint32_t bits;
   memcpy(&bits, &value, sizeof(bits));
   int32_t magnitude = bits & 0x7fffffff;
   return signbit(value) ? -magnitude : magnitude;
}

static double
ulp_error(float actual, double reference)
{
   if (actual == reference)
      return 0;
   if (!isfinite(actual) || !isfinite(reference))
      return INFINITY;
   float rounded = (float)reference;
   float adjacent = nextafterf(rounded, reference < rounded ? -INFINITY : INFINITY);
   double fraction = (reference - rounded) / fabs((double)adjacent - rounded);
   return fabs((double)float_rank(actual) - float_rank(rounded) - fraction);
}

static bool
check_precision(float inputs[VECTORS][4], float pixels[OPS][VECTORS][4],
                bool use_fma)
{
   const char *names[] = {"fdiv", "sqrt", "inversesqrt", "pow",
                          use_fma ? "fma" : "a*b+c"};
   const double limit[] = {2.5, 3.0, 2.0, 16.0, 1.0};
   double worst[OPS] = {0}, reference[OPS] = {0};
   int at[OPS] = {0};
   for (int i = 0; i < VECTORS; ++i) {
      double a = inputs[i][0], b = inputs[i][1], x = inputs[i][2], y = inputs[i][3];
      double ref[OPS] = {a / b, sqrt(x), 1.0 / sqrt(x), pow(x, y), fma(a, b, x)};
      for (int op = 0; op < OPS; ++op) {
         double error = ulp_error(pixels[op][i][0], ref[op]);
         if (i == 0 || error > worst[op]) {
            worst[op] = error;
            reference[op] = ref[op];
            at[op] = i;
         }
      }
   }
   bool ok = true;
   for (int op = 0; op < OPS; ++op) {
      int i = at[op];
      printf("  %-12s max ULP = %.9g (limit %g, vector %d, got %.9g, ref %.17g)\n",
             names[op], worst[op], limit[op], i, pixels[op][i][0], reference[op]);
      if (worst[op] > limit[op])
         ok = fail("%s %.6g ULP exceeds %g at vector %d (a=%a b=%a x=%a y=%a)",
                   names[op], worst[op], limit[op], i, inputs[i][0], inputs[i][1],
                   inputs[i][2], inputs[i][3]);
   }
   return ok;
}

static bool
shader_precision_ulp(void)
{
   struct target target = {0};
   GLuint texture = 0;
   float inputs[VECTORS][4], pixels[OPS][VECTORS][4];
   bool use_fma = glsl >= 400 || sm5;
   bool ok = false;
   printf("  %d FP32 vectors, %s\n", VECTORS,
          use_fma ? "precise fma" : "a*b+c (GLSL 330 lacks precise, contraction allowed)");
   GLuint p = make_program(fullscreen_vs, precision_fs, use_fma ? SM5 : 0, NULL);
   if (!p)
      return false;
   make_vectors(inputs);
   glGenTextures(1, &texture);
   upload_texture(texture, GL_RGBA32F, VECTORS, 1, GL_RGBA, GL_FLOAT, inputs);
   if (create_target(&target, GL_RGBA32F, VECTORS, OPS)) {
      glUseProgram(p);
      glUniform1i(uniform(p, "inputs"), 0);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glReadPixels(0, 0, VECTORS, OPS, GL_RGBA, GL_FLOAT, pixels);
      ok = !reason[0] && check_gl("precision draw/read") &&
           check_precision(inputs, pixels, use_fma);
   }
   glUseProgram(0);
   glDeleteProgram(p);
   glDeleteTextures(1, &texture);
   destroy_target(&target);
   return ok;
}

enum { FRAMES = 200, METHODS = 5, POINTS = 8, SLOTS = 3, ROWS = FRAMES * METHODS };
enum { SUB_FULL, SUB_PART, MAP_FULL, MAP_PART, RING };
static const char *const methods[METHODS] = {
   "SubData full", "SubData partial", "invalidate buffer", "invalidate range",
   "unsynchronized ring"
};

struct vertex {
   float x;
   rgba color;
};

typedef uint32_t uvec4[4];

static const char stream_vs[] =
   "layout(location=0) in float x;\n"
   "layout(location=1) in uvec4 color;\n"
   "flat out uvec4 v;\n"
   "void main() {\n"
   "   gl_Position = vec4((x + 0.5) * 0.25 - 1.0, 0.0, 0.0, 1.0);\n"
   "   v = color;\n"
   "}\n";

static const char stream_fs[] =
   "flat in uvec4 v;\n"
   "out vec4 result;\n"
   "#ifdef USE_SSBO\n"
   "layout(std430) buffer Data { uvec4 values[]; };\n"
   "#endif\n"
   "void main() {\n"
   "   result = vec4(v) / 255.0;\n"
   "#ifdef USE_SSBO\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   values[p.y * 8 + p.x] = v;\n"
   "#endif\n"
   "}\n";

static bool
wait_slot(GLsync *slot, int frame)
{
   if (!*slot)
      return true;
   GLenum status = glClientWaitSync(*slot, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ULL);
   glDeleteSync(*slot);
   *slot = NULL;
   return status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED ||
          fail("ring slot wait at frame %d returned 0x%04x", frame, status);
}

static bool
update_stream(int frame, int method, struct vertex *v)
{
   bool partial = method == SUB_PART || method == MAP_PART;
   int first = partial ? 2 : 0;
   int count = partial ? 4 : POINTS;
   int row = frame * METHODS + method;
   for (int i = first; i < first + count; ++i) {
      int source = partial ? POINTS - 1 - i : i;
      int shift = frame + (partial ? method - 1 : method);
      v[i] = (struct vertex){
         .x = (source + shift) % POINTS,
         .color = {frame + 1, 17 * method + i + 1, (row * 37 + i * 11) & 255, 255}
      };
   }
   GLintptr offset = first * sizeof(*v);
   GLsizeiptr size = count * sizeof(*v);
   if (method == SUB_FULL || method == SUB_PART) {
      glBufferSubData(GL_ARRAY_BUFFER, offset, size, v + first);
      return true;
   }
   GLbitfield flags = GL_MAP_WRITE_BIT;
   if (method == MAP_FULL)
      flags |= GL_MAP_INVALIDATE_BUFFER_BIT;
   else if (method == MAP_PART)
      flags |= GL_MAP_INVALIDATE_RANGE_BIT;
   else {
      flags |= GL_MAP_UNSYNCHRONIZED_BIT;
      offset = (frame % SLOTS) * size;
   }
   void *dest = glMapBufferRange(GL_ARRAY_BUFFER, offset, size, flags);
   if (!dest)
      return fail("frame %d %s map failed (0x%04x)", frame, methods[method], glGetError());
   memcpy(dest, v + first, size);
   return glUnmapBuffer(GL_ARRAY_BUFFER) ||
          fail("frame %d %s unmap failed", frame, methods[method]);
}

static bool
verify_gpu_buffer(GLenum target, GLuint buffer, int rows, rgba expected[][POINTS])
{
   const char *name = target == GL_TRANSFORM_FEEDBACK_BUFFER ? "transform feedback" : "SSBO";
   glBindBuffer(target, buffer);
   const uvec4 *data = glMapBufferRange(target, 0, rows * POINTS * sizeof(uvec4),
                                        GL_MAP_READ_BIT);
   if (!data)
      return fail("%s read map failed (0x%04x)", name, glGetError());
   bool ok = true;
   for (int r = 0; ok && r < rows; ++r) {
      for (int x = 0; ok && x < POINTS; ++x) {
         for (int c = 0; c < 4; ++c) {
            uint32_t value = data[r * POINTS + x][c];
            if (value != expected[r][x][c]) {
               ok = fail("%s frame %d %s item %d channel %d got %u, expected %u",
                         name, rows == FRAMES ? r : r / METHODS,
                         rows == FRAMES ? methods[RING] : methods[r % METHODS],
                         x, c, value, expected[r][x][c]);
               break;
            }
         }
      }
   }
   if (!glUnmapBuffer(target))
      return fail("%s read unmap failed", name);
   return ok;
}

static void
set_vertex_buffer(GLuint buffer)
{
   glBindBuffer(GL_ARRAY_BUFFER, buffer);
   glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, sizeof(struct vertex), NULL);
   glVertexAttribIPointer(1, 4, GL_UNSIGNED_BYTE, sizeof(struct vertex),
                          (const void *)offsetof(struct vertex, color));
}

static double
time_ms(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1000.0 + t.tv_nsec / 1.0e6;
}

static bool
busy_vbo_streaming_crc(void)
{
   enum { STREAM, RING_BUFFER, FEEDBACK, STORAGE, BUFFERS };
   GLuint buffers[BUFFERS] = {0};
   GLsync fences[SLOTS] = {0};
   struct target target = {0};
   struct vertex vertices[POINTS];
   rgba expected[ROWS][POINTS] = {0}, pixels[ROWS][POINTS];
   rgba captured[FRAMES][POINTS];
   bool ok = false;
   bool use_ssbo = ssbo && (version >= 42 ||
                            epoxy_has_gl_extension("GL_ARB_shader_image_load_store"));
   double start = time_ms();
   GLuint p = make_program(stream_vs, stream_fs, use_ssbo ? SSBO : 0, "v");
   if (!p)
      return false;
   if (!create_target(&target, GL_RGBA8, POINTS, ROWS))
      goto done;
   glUseProgram(p);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glGenBuffers(BUFFERS, buffers);
   glBindBuffer(GL_ARRAY_BUFFER, buffers[STREAM]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), NULL, GL_STREAM_DRAW);
   glBindBuffer(GL_ARRAY_BUFFER, buffers[RING_BUFFER]);
   glBufferData(GL_ARRAY_BUFFER, SLOTS * sizeof(vertices), NULL, GL_STREAM_DRAW);
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buffers[FEEDBACK]);
   glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, FRAMES * POINTS * sizeof(uvec4),
                NULL, GL_STREAM_READ);
   if (use_ssbo) {
      glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[STORAGE]);
      glBufferData(GL_SHADER_STORAGE_BUFFER, ROWS * POINTS * sizeof(uvec4),
                   NULL, GL_STREAM_READ);
      glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffers[STORAGE]);
   } else if (!ssbo) {
      puts("  [SKIP] SSBO readback requires GL 4.3 or GL_ARB_shader_storage_buffer_object");
   } else {
      puts("  [SKIP] glMemoryBarrier requires GL 4.2 or GL_ARB_shader_image_load_store");
   }
   if (!check_gl("stream setup"))
      goto done;

   start = time_ms();
   for (int frame = 0; frame < FRAMES; ++frame) {
      set_vertex_buffer(buffers[STREAM]);
      int slot = frame % SLOTS;
      for (int method = 0; method < METHODS; ++method) {
         int row = frame * METHODS + method;
         glViewport(0, row, POINTS, 1);
         if (method == RING) {
            if (!wait_slot(&fences[slot], frame))
               goto done;
            set_vertex_buffer(buffers[RING_BUFFER]);
         }
         if (!update_stream(frame, method, vertices))
            goto done;
         for (int i = 0; i < POINTS; ++i) {
            memcpy(expected[row][(int)vertices[i].x], vertices[i].color, sizeof(rgba));
            if (method == RING)
               memcpy(captured[frame][i], vertices[i].color, sizeof(rgba));
         }
         if (method == RING) {
            GLsizeiptr bytes = POINTS * sizeof(uvec4);
            glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffers[FEEDBACK],
                              frame * bytes, bytes);
            glBeginTransformFeedback(GL_POINTS);
            glDrawArrays(GL_POINTS, slot * POINTS, POINTS);
            glEndTransformFeedback();
            fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (!fences[slot]) {
               fail("frame %d fence creation failed", frame);
               goto done;
            }
         } else {
            glDrawArrays(GL_POINTS, 0, POINTS);
         }
         GLenum error = glGetError();
         if (error != GL_NO_ERROR) {
            fail("frame %d %s GL error 0x%04x", frame, methods[method], error);
            goto done;
         }
      }
   }
   if (use_ssbo)
      glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
   if (!verify_gpu_buffer(GL_TRANSFORM_FEEDBACK_BUFFER, buffers[FEEDBACK],
                          FRAMES, captured))
      goto done;
   if (use_ssbo && !verify_gpu_buffer(GL_SHADER_STORAGE_BUFFER, buffers[STORAGE],
                                      ROWS, expected))
      goto done;
   glReadPixels(0, 0, POINTS, ROWS, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("stream readback"))
      goto done;
   for (int r = 0; r < ROWS; ++r) {
      for (int x = 0; x < POINTS; ++x) {
         if (!pixel_equal(methods[r % METHODS], r / METHODS, x, pixels[r][x],
                          expected[r][x]))
            goto done;
      }
   }
   ok = true;

done:
   printf("  VBO streaming (%d frames x %d updates, TF%s) elapsed %.3f ms\n",
          FRAMES, METHODS, use_ssbo ? " + SSBO" : "", time_ms() - start);
   for (int i = 0; i < SLOTS; ++i) {
      if (fences[i])
         glDeleteSync(fences[i]);
   }
   glDisableVertexAttribArray(0);
   glDisableVertexAttribArray(1);
   glDeleteBuffers(BUFFERS, buffers);
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static const char gather_fs[] =
   "uniform sampler2D tex;\n"
   "uniform int test;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   const vec2 uv = vec2(0.5);\n"
   "   const ivec2 off = ivec2(1, -1);\n"
   "   switch (test) {\n"
   "   case 0: result = textureGather(tex, uv); break;\n"
   "   case 1: result = textureGatherOffset(tex, uv, off); break;\n"
   "#ifdef USE_SM5\n"
   "   case 2: result = textureGather(tex, uv, 0); break;\n"
   "   case 3: result = textureGatherOffset(tex, uv, off, 0); break;\n"
   "   case 4: result = textureGather(tex, uv, 1); break;\n"
   "   case 5: result = textureGatherOffset(tex, uv, off, 1); break;\n"
   "   case 6: result = textureGather(tex, uv, 2); break;\n"
   "   case 7: result = textureGatherOffset(tex, uv, off, 2); break;\n"
   "   case 8: result = textureGather(tex, uv, 3); break;\n"
   "   case 9: result = textureGatherOffset(tex, uv, off, 3); break;\n"
   "#endif\n"
   "   }\n"
   "}\n";

static bool
check_gather(void)
{
   struct target target = {0};
   GLuint texture = 0;
   rgba texels[4][4];
   for (int y = 0; y < 4; ++y) {
      for (int x = 0; x < 4; ++x) {
         for (int c = 0; c < 4; ++c)
            texels[y][x][c] = 1 + 64 * c + 4 * (4 * y + x);
      }
   }
   GLuint p = make_program(fullscreen_vs, gather_fs, GATHER | (sm5 ? SM5 : 0), NULL);
   if (!p)
      return false;
   glGenTextures(1, &texture);
   upload_texture(texture, sm5 ? GL_RGBA8 : GL_R8, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE,
                  texels);
   glUseProgram(p);
   glUniform1i(uniform(p, "tex"), 0);
   GLint test = uniform(p, "test");
   bool ok = !reason[0] && create_target(&target, GL_RGBA8, 1, 1);
   for (int i = 0; ok && i < (sm5 ? 10 : 2); ++i) {
      int c = i < 2 ? 0 : i / 2 - 1;
      int x = 1 + (i & 1), y = 1 - (i & 1);
      rgba want = {texels[y+1][x][c], texels[y+1][x+1][c],
                   texels[y][x+1][c], texels[y][x][c]};
      rgba got;
      glUniform1i(test, i);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
      ok = check_gl("gather draw/read") &&
           pixel_equal(i & 1 ? "textureGatherOffset" : "textureGather", c, 0, got, want);
   }
   glUseProgram(0);
   glDeleteProgram(p);
   glDeleteTextures(1, &texture);
   destroy_target(&target);
   return ok;
}

static const char fetch_fs[] =
   "uniform sampler2DMS src;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   result = texelFetch(src, ivec2(1, 1), int(gl_FragCoord.x));\n"
   "}\n";

static const char mask_fs[] =
   "uniform int index;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   result = vec4(float(index) * 0.25, 0.5, 0.25, 1.0);\n"
   "}\n";

static const char sample_fs[] =
   "out vec4 result;\n"
   "void main() {\n"
   "   result = vec4(gl_SamplePosition, float(gl_SampleID) * 0.25, 1.0);\n"
   "}\n";

static const char interp_vs[] =
   "out vec2 pos;\n"
   "centroid out vec2 center;\n"
   "void main() {\n"
   "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
   "   gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0);\n"
   "   pos = p * 4.0 - 1.0;\n"
   "   center = pos;\n"
   "}\n";

static const char interp_fs[] =
   "in vec2 pos;\n"
   "centroid in vec2 center;\n"
   "uniform int index;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   if (index < 0)\n"
   "      result = vec4(interpolateAtCentroid(pos), center) * 0.5 + 0.25;\n"
   "   else\n"
   "      result = vec4(interpolateAtSample(pos, index),\n"
   "                    interpolateAtOffset(pos, vec2(-0.25, 0.125)));\n"
   "}\n";

enum ms_pass { MASK, SHADING, INTERPOLATE, CENTROID };

static bool
check_samples(enum ms_pass pass, float values[4][4], float positions[4][2])
{
   const char *names[] = {"sample mask", "sample position/ID",
                          "interpolateAtSample/Offset", "interpolateAtCentroid"};
   const float tolerance = 1.5f / 255.0f;
   for (int i = 0; i < 4; ++i) {
      float *v = values[i];
      float want[4] = {positions[i][0], positions[i][1], i * 0.25f, 1.0f};
      if (pass == MASK) {
         want[0] = i * 0.25f;
         want[1] = 0.5f;
         want[2] = 0.25f;
      } else if (pass == INTERPOLATE) {
         want[2] = 0.25f;
         want[3] = 0.625f;
      } else if (pass == CENTROID) {
         for (int c = 0; c < 2; ++c) {
            if (!(v[c] >= 0.25f - tolerance && v[c] <= 0.75f + tolerance &&
                  fabsf(v[c] - v[c + 2]) <= tolerance))
               return fail("interpolateAtCentroid sample %d axis %d got %g, centroid %g",
                           i, c, v[c], v[c + 2]);
         }
         continue;
      }
      for (int c = 0; c < 4; ++c) {
         if (!(fabsf(v[c] - want[c]) <= tolerance))
            return fail("%s sample %d channel %d got %g, expected %g",
                        names[pass], i, c, v[c], want[c]);
      }
      if (pass == SHADING || pass == INTERPOLATE) {
         for (int j = 0; j < i; ++j) {
            if (v[0] == values[j][0] && v[1] == values[j][1])
               return fail("%s samples %d and %d have identical positions", names[pass], j, i);
         }
      }
   }
   return true;
}

static bool
check_msaa(void)
{
   struct target readback = {0};
   GLuint ms = 0, texture = 0, fetch = 0, mask = 0, shading = 0, interp = 0;
   bool ok = false;
   float positions[4][2] = {0};
   if (!create_target(&readback, GL_RGBA32F, 4, 1))
      goto done;
   glGenTextures(1, &texture);
   glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, texture);
   glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 4, 4, GL_TRUE);
   glGenFramebuffers(1, &ms);
   glBindFramebuffer(GL_FRAMEBUFFER, ms);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                          GL_TEXTURE_2D_MULTISAMPLE, texture, 0);
   glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0);
   if (!check_gl("4x RGBA8 texture") || !complete())
      goto done;
   GLint samples = 0;
   glGetIntegerv(GL_SAMPLES, &samples);
   if (samples != 4) {
      fail("expected 4 samples, got %d", samples);
      goto done;
   }
   printf("  MSAA 4x positions");
   for (int i = 0; i < 4; ++i) {
      glGetMultisamplefv(GL_SAMPLE_POSITION, i, positions[i]);
      printf(" (%g,%g)", positions[i][0], positions[i][1]);
   }
   putchar('\n');
   if (!check_gl("sample positions"))
      goto done;
   fetch = make_program(fullscreen_vs, fetch_fs, 0, NULL);
   mask = make_program(fullscreen_vs, mask_fs, 0, NULL);
   if (sample_shading)
      shading = make_program(fullscreen_vs, sample_fs, SAMPLE_SHADING, NULL);
   else
      puts("  [SKIP] per-sample shading requires GL 4.0 or GL_ARB_sample_shading");
   if (sm5)
      interp = make_program(interp_vs, interp_fs, SM5, NULL);
   else
      puts("  [SKIP] interpolation functions require GL 4.0 or GL_ARB_gpu_shader5");
   if (!fetch || !mask || (sample_shading && !shading) || (sm5 && !interp))
      goto done;
   glUseProgram(fetch);
   glUniform1i(uniform(fetch, "src"), 0);
   glEnable(GL_MULTISAMPLE);
   for (enum ms_pass pass = MASK; pass <= CENTROID; ++pass) {
      GLuint p = pass == MASK ? mask : pass == SHADING ? shading : interp;
      if (!p)
         continue;
      glBindFramebuffer(GL_FRAMEBUFFER, ms);
      glViewport(0, 0, 4, 4);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(p);
      if (pass == SHADING) {
         glEnable(GL_SAMPLE_SHADING);
         if (version >= 40)
            glMinSampleShading(1.0f);
         else
            glMinSampleShadingARB(1.0f);
         glDrawArrays(GL_TRIANGLES, 0, 3);
         glDisable(GL_SAMPLE_SHADING);
      } else if (pass == CENTROID) {
         glUniform1i(uniform(p, "index"), -1);
         glDrawArrays(GL_TRIANGLES, 0, 3);
      } else {
         GLint index = uniform(p, "index");
         glEnable(GL_SAMPLE_MASK);
         for (int i = 0; i < 4; ++i) {
            glSampleMaski(0, 1u << i);
            glUniform1i(index, i);
            glDrawArrays(GL_TRIANGLES, 0, 3);
         }
         glSampleMaski(0, ~0u);
         glDisable(GL_SAMPLE_MASK);
      }
      glBindFramebuffer(GL_FRAMEBUFFER, readback.fbo);
      glViewport(0, 0, 4, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, texture);
      glUseProgram(fetch);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      float values[4][4];
      glReadPixels(0, 0, 4, 1, GL_RGBA, GL_FLOAT, values);
      glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0);
      if (reason[0] || !check_gl("MSAA draw/texelFetch/read") ||
          !check_samples(pass, values, positions))
         goto done;
   }
   ok = true;
done:
   glUseProgram(0);
   glDeleteProgram(fetch);
   glDeleteProgram(mask);
   glDeleteProgram(shading);
   glDeleteProgram(interp);
   glDeleteFramebuffers(1, &ms);
   glDeleteTextures(1, &texture);
   destroy_target(&readback);
   return ok;
}

static bool
gather_sm5_and_msaa_interp(void)
{
   if (gather) {
      if (!check_gather())
         return false;
      if (!sm5)
         puts("  [SKIP] gather component selection requires GL 4.0 or GL_ARB_gpu_shader5");
   } else {
      puts("  [SKIP] texture gathers require GL 4.0 or GL_ARB_texture_gather");
   }
   return check_msaa();
}

static const struct {
   const char *name;
   bool (*run)(void);
} tests[] = {
   {"dynamic_sampler_nonzero_base", dynamic_sampler_nonzero_base},
   {"dynamic_ubo_nonzero_base", dynamic_ubo_nonzero_base},
   {"shader_precision_ulp", shader_precision_ulp},
   {"busy_vbo_streaming_crc", busy_vbo_streaming_crc},
   {"gather_sm5_and_msaa_interp", gather_sm5_and_msaa_interp}
};

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IOLBF, 0);
   size_t first = 0, end = COUNT(tests);
   if (argc == 2 && !strcmp(argv[1], "--list")) {
      for (size_t i = 0; i < end; ++i)
         puts(tests[i].name);
      return 0;
   }
   if (argc == 3 && !strcmp(argv[1], "--subtest")) {
      while (first < end && strcmp(tests[first].name, argv[2]))
         ++first;
      if (first == end) {
         fprintf(stderr, "Unknown subtest '%s'. Use --list.\n", argv[2]);
         return 2;
      }
      end = first + 1;
   } else if (argc != 1) {
      bool help = argc == 2 && !strcmp(argv[1], "--help");
      fprintf(help ? stdout : stderr, "Usage: %s [--list | --subtest NAME]\n", argv[0]);
      return help ? 0 : 2;
   }

   struct offscreen s = {0};
   bool ready = init_glx(&s);
   size_t passed = 0;
   for (size_t i = first; i < end; ++i) {
      bool ok = false;
      if (ready) {
         reason[0] = '\0';
         printf("[RUN] %s\n", tests[i].name);
         GLuint vao = 0;
         glGenVertexArrays(1, &vao);
         glBindVertexArray(vao);
         ok = check_gl("VAO setup") && tests[i].run();
         glBindVertexArray(0);
         glDeleteVertexArrays(1, &vao);
         if (!check_gl("subtest cleanup") || reason[0])
            ok = false;
      }
      if (ok) {
         printf("[PASS] %s\n", tests[i].name);
         ++passed;
      } else {
         printf("[FAIL] %s: %s\n", tests[i].name, reason);
      }
   }
   if (s.display) {
      release_drawable(&s);
      XCloseDisplay(s.display);
   }
   printf("%zu/%zu passed\n", passed, end - first);
   return passed == end - first ? 0 : 1;
}
