#define _POSIX_C_SOURCE 200809L
#include <epoxy/glx.h>

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static char reason[4096];
static int version, glsl;
static bool has_tess;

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
      GLX_CONTEXT_MAJOR_VERSION_ARB, 4, GLX_CONTEXT_MINOR_VERSION_ARB, 6,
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
      return fail("GLX 4.6 core context failed with pbuffer and hidden window (X error %d)",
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
   if (!(profile & GL_CONTEXT_CORE_PROFILE_BIT) || version < 46 || glsl < 460)
      return fail("OpenGL 4.6 core and GLSL 460 required (got %d / %d)", version, glsl);
   const char *expected = getenv("STAGE3D_RENDERER");
   if (expected && !strstr(renderer, expected))
      return fail("expected renderer containing '%s', got '%s'", expected, renderer);

   has_tess = epoxy_has_gl_extension("GL_ARB_tessellation_shader");
   glDisable(GL_DITHER);
   return check_gl("context setup");
}

static const char *
stage_name(GLenum stage)
{
   switch (stage) {
   case GL_VERTEX_SHADER:
      return "vertex";
   case GL_TESS_CONTROL_SHADER:
      return "tess_control";
   case GL_TESS_EVALUATION_SHADER:
      return "tess_evaluation";
   case GL_GEOMETRY_SHADER:
      return "geometry";
   default:
      return "fragment";
   }
}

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
      fail("%s shader compilation failed: %s", stage_name(stage), log);
   }
   glDeleteShader(shader);
   return ok;
}

static GLuint
make_program(const char *vs, const char *tcs, const char *tes, const char *gs,
             const char *fs, GLsizei xfb_count, const char *const *xfb_varyings,
             GLenum xfb_mode)
{
   const char *header = "#version 460 core\n";
   GLuint program = glCreateProgram();
   if (!program) {
      fail("glCreateProgram failed");
      return 0;
   }
   if (!attach(program, GL_VERTEX_SHADER, header, vs) ||
       (tcs && !attach(program, GL_TESS_CONTROL_SHADER, header, tcs)) ||
       (tes && !attach(program, GL_TESS_EVALUATION_SHADER, header, tes)) ||
       (gs && !attach(program, GL_GEOMETRY_SHADER, header, gs)) ||
       (fs && !attach(program, GL_FRAGMENT_SHADER, header, fs))) {
      glDeleteProgram(program);
      return 0;
   }
   if (xfb_count > 0)
      glTransformFeedbackVaryings(program, xfb_count, xfb_varyings, xfb_mode);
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

struct target {
   GLuint fbo, color, depth;
};

static bool
complete(void)
{
   GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   return status == GL_FRAMEBUFFER_COMPLETE ||
          fail("incomplete framebuffer (0x%04x)", status);
}

static bool
create_target(struct target *t, GLenum color_fmt, GLenum depth_fmt,
              int width, int height)
{
   glGenFramebuffers(1, &t->fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
   glGenRenderbuffers(1, &t->color);
   glBindRenderbuffer(GL_RENDERBUFFER, t->color);
   glRenderbufferStorage(GL_RENDERBUFFER, color_fmt, width, height);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, t->color);
   if (depth_fmt) {
      glGenRenderbuffers(1, &t->depth);
      glBindRenderbuffer(GL_RENDERBUFFER, t->depth);
      glRenderbufferStorage(GL_RENDERBUFFER, depth_fmt, width, height);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, t->depth);
   }
   glViewport(0, 0, width, height);
   glClearColor(0, 0, 0, 0);
   if (!complete())
      return false;
   glClear(GL_COLOR_BUFFER_BIT | (depth_fmt ? GL_DEPTH_BUFFER_BIT : 0));
   return check_gl("render target setup");
}

static void
destroy_target(struct target *t)
{
   glDeleteFramebuffers(1, &t->fbo);
   glDeleteRenderbuffers(1, &t->color);
   if (t->depth)
      glDeleteRenderbuffers(1, &t->depth);
   *t = (struct target){0};
}

typedef uint8_t rgba[4];

static bool
pixel_equal(const char *test, int x, int y, const rgba got, const rgba want)
{
   return !memcmp(got, want, sizeof(rgba)) ||
          fail("%s pixel (%d,%d) got (%u,%u,%u,%u), expected (%u,%u,%u,%u)",
               test, x, y, got[0], got[1], got[2], got[3],
               want[0], want[1], want[2], want[3]);
}

static bool
gl46_version_and_caps(void)
{
   GLint major = 0, minor = 0, max_patch_verts = 0;
   glGetIntegerv(GL_MAJOR_VERSION, &major);
   glGetIntegerv(GL_MINOR_VERSION, &minor);
   glGetIntegerv(GL_MAX_PATCH_VERTICES, &max_patch_verts);
   if (!check_gl("gl46_version_and_caps queries"))
      return false;
   if (!(major == 4 && minor >= 6))
      return fail("expected OpenGL >= 4.6, got %d.%d", major, minor);
   if (!has_tess)
      return fail("GL_ARB_tessellation_shader not advertised");
   if (max_patch_verts < 32)
      return fail("GL_MAX_PATCH_VERTICES = %d, expected >= 32", max_patch_verts);
   printf("  OpenGL %d.%d, GL_ARB_tessellation_shader=yes, GL_MAX_PATCH_VERTICES=%d\n",
          major, minor, max_patch_verts);
   return true;
}

static bool
tess_tri_basic(void)
{
   static const char vs[] =
      "layout(location=0) in vec2 pos;\n"
      "layout(location=1) in vec3 col;\n"
      "out vec3 v_col;\n"
      "void main() {\n"
      "   gl_Position = vec4(pos, 0.0, 1.0);\n"
      "   v_col = col;\n"
      "}\n";
   static const char tcs[] =
      "layout(vertices = 3) out;\n"
      "in vec3 v_col[];\n"
      "out vec3 tc_col[];\n"
      "void main() {\n"
      "   gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;\n"
      "   tc_col[gl_InvocationID] = v_col[gl_InvocationID];\n"
      "   if (gl_InvocationID == 0) {\n"
      "      gl_TessLevelInner[0] = 4.0;\n"
      "      gl_TessLevelOuter[0] = 4.0;\n"
      "      gl_TessLevelOuter[1] = 4.0;\n"
      "      gl_TessLevelOuter[2] = 4.0;\n"
      "   }\n"
      "}\n";
   static const char tes[] =
      "layout(triangles, equal_spacing, ccw) in;\n"
      "in vec3 tc_col[];\n"
      "out vec3 te_col;\n"
      "void main() {\n"
      "   vec3 b = gl_TessCoord;\n"
      "   vec4 p = b.x * gl_in[0].gl_Position +\n"
      "            b.y * gl_in[1].gl_Position +\n"
      "            b.z * gl_in[2].gl_Position;\n"
      "   gl_Position = p;\n"
      "   te_col = b.x * tc_col[0] + b.y * tc_col[1] + b.z * tc_col[2];\n"
      "}\n";
   static const char fs[] =
      "in vec3 te_col;\n"
      "out vec4 frag;\n"
      "void main() {\n"
      "   frag = vec4(te_col, 1.0);\n"
      "}\n";

   static const float verts[] = {
      -0.8f, -0.8f,  1.0f, 0.0f, 0.0f,
       0.8f, -0.8f,  0.0f, 1.0f, 0.0f,
       0.0f,  0.8f,  0.0f, 0.0f, 1.0f,
   };

   const int W = 64, H = 64;
   struct target target = {0};
   GLuint p = 0, vbo = 0;
   rgba *pixels = NULL;
   bool ok = false;

   if (!create_target(&target, GL_RGBA8, 0, W, H))
      goto done;
   p = make_program(vs, tcs, tes, NULL, fs, 0, NULL, 0);
   if (!p)
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                         (void *)(2 * sizeof(float)));

   glUseProgram(p);
   glPatchParameteri(GL_PATCH_VERTICES, 3);
   glDrawArrays(GL_PATCHES, 0, 3);

   pixels = calloc((size_t)W * H, sizeof(rgba));
   if (!pixels) {
      fail("oom");
      goto done;
   }
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("tess_tri_basic draw/read"))
      goto done;

   int covered = 0;
   for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
         if (pixels[(size_t)y * W + x][3] == 255)
            ++covered;
      }
   }
   if (covered < 1000) {
      fail("tess_tri_basic covered %d pixels, expected >= 1000", covered);
      goto done;
   }

   const rgba *c = &pixels[(size_t)(H / 3) * W + (W / 2)];
   if ((*c)[3] != 255) {
      fail("tess_tri_basic center pixel not covered");
      goto done;
   }
   if (!((*c)[0] > 40 && (*c)[1] > 40 && (*c)[2] > 40)) {
      fail("tess_tri_basic center RGB (%u,%u,%u) not smoothly interpolated",
           (*c)[0], (*c)[1], (*c)[2]);
      goto done;
   }
   const rgba *corner = &pixels[0];
   const rgba zero = {0, 0, 0, 0};
   if (!pixel_equal("tess_tri_basic corner", 0, 0, *corner, zero))
      goto done;

   const rgba *bl = &pixels[(size_t)10 * W + 12];
   const rgba *br = &pixels[(size_t)10 * W + (W - 13)];
   const rgba *top = &pixels[(size_t)50 * W + (W / 2)];
   if (!((*bl)[0] > (*bl)[1] && (*bl)[0] > (*bl)[2] &&
         (*br)[1] > (*br)[0] && (*br)[1] > (*br)[2] &&
         (*top)[2] > (*top)[0] && (*top)[2] > (*top)[1])) {
      fail("tess_tri_basic corner dominance wrong: bl=(%u,%u,%u) br=(%u,%u,%u) top=(%u,%u,%u)",
           (*bl)[0], (*bl)[1], (*bl)[2],
           (*br)[0], (*br)[1], (*br)[2],
           (*top)[0], (*top)[1], (*top)[2]);
      goto done;
   }

   printf("  covered=%d center=(%u,%u,%u,%u) bl=(%u,%u,%u) br=(%u,%u,%u) top=(%u,%u,%u)\n",
          covered, (*c)[0], (*c)[1], (*c)[2], (*c)[3],
          (*bl)[0], (*bl)[1], (*bl)[2],
          (*br)[0], (*br)[1], (*br)[2],
          (*top)[0], (*top)[1], (*top)[2]);
   ok = true;

done:
   free(pixels);
   glDeleteBuffers(1, &vbo);
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static bool
tess_quad_passthrough_tcs(void)
{
   static const char vs[] =
      "layout(location=0) in vec2 pos;\n"
      "void main() {\n"
      "   gl_Position = vec4(pos, 0.0, 1.0);\n"
      "}\n";
   static const char tes[] =
      "layout(quads, equal_spacing, ccw) in;\n"
      "out vec2 te_uv;\n"
      "void main() {\n"
      "   vec4 p0 = mix(gl_in[0].gl_Position, gl_in[1].gl_Position, gl_TessCoord.x);\n"
      "   vec4 p1 = mix(gl_in[3].gl_Position, gl_in[2].gl_Position, gl_TessCoord.x);\n"
      "   gl_Position = mix(p0, p1, gl_TessCoord.y);\n"
      "   te_uv = gl_TessCoord.xy;\n"
      "}\n";
   static const char fs[] =
      "in vec2 te_uv;\n"
      "out vec4 frag;\n"
      "void main() {\n"
      "   frag = vec4(te_uv.x, te_uv.y, 0.5, 1.0);\n"
      "}\n";

   static const float verts[] = {
      -0.75f, -0.75f,
       0.75f, -0.75f,
       0.75f,  0.75f,
      -0.75f,  0.75f,
   };

   const int W = 64, H = 64;
   struct target target = {0};
   GLuint p = 0, vbo = 0;
   rgba *pixels = NULL;
   bool ok = false;

   if (!create_target(&target, GL_RGBA8, 0, W, H))
      goto done;
   p = make_program(vs, NULL, tes, NULL, fs, 0, NULL, 0);
   if (!p)
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);

   const float outer[4] = {4.0f, 4.0f, 4.0f, 4.0f};
   const float inner[2] = {4.0f, 4.0f};
   glUseProgram(p);
   glPatchParameteri(GL_PATCH_VERTICES, 4);
   glPatchParameterfv(GL_PATCH_DEFAULT_OUTER_LEVEL, outer);
   glPatchParameterfv(GL_PATCH_DEFAULT_INNER_LEVEL, inner);
   glDrawArrays(GL_PATCHES, 0, 4);

   pixels = calloc((size_t)W * H, sizeof(rgba));
   if (!pixels) {
      fail("oom");
      goto done;
   }
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("tess_quad_passthrough_tcs draw/read"))
      goto done;

   int covered = 0, expected_outside = 0;
   for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
         float ndc_x = ((x + 0.5f) / W) * 2.0f - 1.0f;
         float ndc_y = ((y + 0.5f) / H) * 2.0f - 1.0f;
         const rgba *px = &pixels[(size_t)y * W + x];
         bool inside = fabsf(ndc_x) < 0.70f && fabsf(ndc_y) < 0.70f;
         bool outside = fabsf(ndc_x) > 0.80f || fabsf(ndc_y) > 0.80f;
         if (inside) {
            if ((*px)[3] != 255) {
               fail("tess_quad_passthrough_tcs missing coverage at (%d,%d)", x, y);
               goto done;
            }
            float u = (ndc_x + 0.75f) / 1.5f;
            float v = (ndc_y + 0.75f) / 1.5f;
            int wr = (int)lroundf(u * 255.0f);
            int wg = (int)lroundf(v * 255.0f);
            if (abs((int)(*px)[0] - wr) > 3 || abs((int)(*px)[1] - wg) > 3 ||
                abs((int)(*px)[2] - 128) > 2) {
               fail("tess_quad_passthrough_tcs (%d,%d) got (%u,%u,%u,%u), want (~%d,~%d,128,255)",
                    x, y, (*px)[0], (*px)[1], (*px)[2], (*px)[3], wr, wg);
               goto done;
            }
            ++covered;
         } else if (outside) {
            if ((*px)[0] || (*px)[1] || (*px)[2] || (*px)[3]) {
               fail("tess_quad_passthrough_tcs unexpected pixel outside quad at (%d,%d): (%u,%u,%u,%u)",
                    x, y, (*px)[0], (*px)[1], (*px)[2], (*px)[3]);
               goto done;
            }
            ++expected_outside;
         }
      }
   }
   printf("  covered=%d outside_clear=%d\n", covered, expected_outside);
   ok = true;

done:
   free(pixels);
   glDeleteBuffers(1, &vbo);
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static bool
tess_isolines_xfb(void)
{
   static const char vs[] =
      "layout(location=0) in vec2 pos;\n"
      "void main() {\n"
      "   gl_Position = vec4(pos, 0.0, 1.0);\n"
      "}\n";
   static const char tes[] =
      "layout(isolines, equal_spacing) in;\n"
      "out vec2 tf_pos;\n"
      "void main() {\n"
      "   float u = gl_TessCoord.x;\n"
      "   float v = gl_TessCoord.y;\n"
      "   vec4 p = vec4(mix(-0.5, 0.5, u), mix(-0.5, 0.5, v), 0.0, 1.0);\n"
      "   gl_Position = p;\n"
      "   tf_pos = p.xy;\n"
      "}\n";

   static const float verts[] = {
      -0.5f, -0.5f,
       0.5f, -0.5f,
       0.5f,  0.5f,
      -0.5f,  0.5f,
   };
   const char *const varyings[] = {"tf_pos"};
   const float outer[4] = {3.0f, 4.0f, 1.0f, 1.0f};
   const float inner[2] = {1.0f, 1.0f};
   const GLuint expected_prims = 3u * 4u;
   const GLuint expected_verts = expected_prims * 2u;

   GLuint p = 0, vbo = 0, xfb_buf = 0, q = 0;
   float out[128];
   bool ok = false;

   p = make_program(vs, NULL, tes, NULL, NULL, 1, varyings, GL_INTERLEAVED_ATTRIBS);
   if (!p)
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);

   memset(out, 0, sizeof(out));
   glGenBuffers(1, &xfb_buf);
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, xfb_buf);
   glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(out), out, GL_STATIC_READ);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, xfb_buf);

   glGenQueries(1, &q);
   glEnable(GL_RASTERIZER_DISCARD);
   glUseProgram(p);
   glPatchParameteri(GL_PATCH_VERTICES, 4);
   glPatchParameterfv(GL_PATCH_DEFAULT_OUTER_LEVEL, outer);
   glPatchParameterfv(GL_PATCH_DEFAULT_INNER_LEVEL, inner);

   glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q);
   glBeginTransformFeedback(GL_LINES);
   glDrawArrays(GL_PATCHES, 0, 4);
   glEndTransformFeedback();
   glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
   glDisable(GL_RASTERIZER_DISCARD);

   GLuint written = 0;
   glGetQueryObjectuiv(q, GL_QUERY_RESULT, &written);
   glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(out), out);
   if (!check_gl("tess_isolines_xfb draw/query/read"))
      goto done;

   if (written != expected_prims) {
      fail("tess_isolines_xfb primitives written = %u, expected %u",
           written, expected_prims);
      goto done;
   }

   for (GLuint i = 0; i < expected_verts * 2u; ++i) {
      if (!isfinite(out[i])) {
         fail("tess_isolines_xfb non-finite coord at float %u: %g", i, out[i]);
         goto done;
      }
      if (out[i] < -0.501f || out[i] > 0.501f) {
         fail("tess_isolines_xfb coord out of range at float %u: %g", i, out[i]);
         goto done;
      }
   }

   printf("  primitives=%u vertices=%u sample0=(%.3f,%.3f)->(%.3f,%.3f)\n",
          written, expected_verts, out[0], out[1], out[2], out[3]);
   ok = true;

done:
   glDisable(GL_RASTERIZER_DISCARD);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
   glDeleteQueries(1, &q);
   glDeleteBuffers(1, &xfb_buf);
   glDeleteBuffers(1, &vbo);
   glUseProgram(0);
   glDeleteProgram(p);
   return ok;
}

static bool
tess_to_gs_chain(void)
{
   static const char vs[] =
      "layout(location=0) in vec2 pos;\n"
      "void main() {\n"
      "   gl_Position = vec4(pos, 0.0, 1.0);\n"
      "}\n";
   static const char tcs[] =
      "layout(vertices = 3) out;\n"
      "void main() {\n"
      "   gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;\n"
      "   if (gl_InvocationID == 0) {\n"
      "      gl_TessLevelInner[0] = 2.0;\n"
      "      gl_TessLevelOuter[0] = 2.0;\n"
      "      gl_TessLevelOuter[1] = 2.0;\n"
      "      gl_TessLevelOuter[2] = 2.0;\n"
      "   }\n"
      "}\n";
   static const char tes[] =
      "layout(triangles, equal_spacing, ccw) in;\n"
      "out vec3 te_col;\n"
      "void main() {\n"
      "   vec3 b = gl_TessCoord;\n"
      "   gl_Position = b.x * gl_in[0].gl_Position +\n"
      "                 b.y * gl_in[1].gl_Position +\n"
      "                 b.z * gl_in[2].gl_Position;\n"
      "   te_col = vec3(0.0, 1.0, 0.0);\n"
      "}\n";
   static const char gs[] =
      "layout(triangles) in;\n"
      "layout(triangle_strip, max_vertices = 3) out;\n"
      "in vec3 te_col[];\n"
      "out vec4 gs_col;\n"
      "void main() {\n"
      "   for (int i = 0; i < 3; ++i) {\n"
      "      vec4 p = gl_in[i].gl_Position;\n"
      "      gl_Position = vec4(p.xy * 0.5, p.z, 1.0);\n"
      "      gs_col = vec4(1.0, 0.0, 1.0 - te_col[i].y, 1.0);\n"
      "      EmitVertex();\n"
      "   }\n"
      "   EndPrimitive();\n"
      "}\n";
   static const char fs[] =
      "in vec4 gs_col;\n"
      "out vec4 frag;\n"
      "void main() {\n"
      "   frag = gs_col;\n"
      "}\n";

   static const float verts[] = {
      -1.0f, -1.0f,
       1.0f, -1.0f,
       0.0f,  1.0f,
   };

   const int W = 64, H = 64;
   struct target target = {0};
   GLuint p = 0, vbo = 0;
   rgba *pixels = NULL;
   bool ok = false;

   if (!create_target(&target, GL_RGBA8, 0, W, H))
      goto done;
   p = make_program(vs, tcs, tes, gs, fs, 0, NULL, 0);
   if (!p)
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);

   glUseProgram(p);
   glPatchParameteri(GL_PATCH_VERTICES, 3);
   glDrawArrays(GL_PATCHES, 0, 3);

   pixels = calloc((size_t)W * H, sizeof(rgba));
   if (!pixels) {
      fail("oom");
      goto done;
   }
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("tess_to_gs_chain draw/read"))
      goto done;

   const rgba gs_red = {255, 0, 0, 255};
   const rgba zero = {0, 0, 0, 0};
   int covered = 0;
   for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
         const rgba *px = &pixels[(size_t)y * W + x];
         if ((*px)[3] != 0) {
            if (!pixel_equal("tess_to_gs_chain", x, y, *px, gs_red))
               goto done;
            ++covered;
         }
      }
   }
   if (covered < 300 || covered > 1200) {
      fail("tess_to_gs_chain covered %d pixels, expected scaled triangle in [300,1200]",
           covered);
      goto done;
   }
   if (!pixel_equal("tess_to_gs_chain outside_bl", 0, 0, pixels[0], zero) ||
       !pixel_equal("tess_to_gs_chain outside_tl", 0, H - 1,
                    pixels[(size_t)(H - 1) * W], zero))
      goto done;

   printf("  covered=%d gs_color=(255,0,0,255)\n", covered);
   ok = true;

done:
   free(pixels);
   glDeleteBuffers(1, &vbo);
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static const struct {
   const char *name;
   bool (*run)(void);
} tests[] = {
   {"gl46_version_and_caps", gl46_version_and_caps},
   {"tess_tri_basic", tess_tri_basic},
   {"tess_quad_passthrough_tcs", tess_quad_passthrough_tcs},
   {"tess_isolines_xfb", tess_isolines_xfb},
   {"tess_to_gs_chain", tess_to_gs_chain}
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
