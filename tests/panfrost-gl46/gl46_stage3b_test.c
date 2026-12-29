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
static bool sm5, oes_gs, xfb3, xfb_overflow, viewport_array, frag_layer_vp;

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
   const char *expected = getenv("STAGE3B_RENDERER");
   if (expected && !strstr(renderer, expected))
      return fail("expected renderer containing '%s', got '%s'", expected, renderer);

   sm5 = version >= 40 || epoxy_has_gl_extension("GL_ARB_gpu_shader5");
   oes_gs = epoxy_has_gl_extension("GL_OES_geometry_shader");
   xfb3 = version >= 40 || epoxy_has_gl_extension("GL_ARB_transform_feedback3");
   xfb_overflow = version >= 46 ||
                  epoxy_has_gl_extension("GL_ARB_transform_feedback_overflow_query");
   viewport_array = version >= 41 || epoxy_has_gl_extension("GL_ARB_viewport_array");
   frag_layer_vp = version >= 43 ||
                   epoxy_has_gl_extension("GL_ARB_fragment_layer_viewport");
   glDisable(GL_DITHER);
   return check_gl("context setup");
}

enum feature {
   FEAT_SM5 = 1,
   FEAT_OES_GS = 2,
   FEAT_VIEWPORT_ARRAY = 4,
   FEAT_FRAG_LAYER_VP = 8
};

static const char *
stage_name(GLenum stage)
{
   if (stage == GL_VERTEX_SHADER)
      return "vertex";
   if (stage == GL_GEOMETRY_SHADER)
      return "geometry";
   return "fragment";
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
make_program(const char *vs, const char *gs, const char *fs, unsigned features,
             GLsizei xfb_count, const char *const *xfb_varyings, GLenum xfb_mode)
{
   int level = 330;
   if ((features & FEAT_FRAG_LAYER_VP) && glsl >= 430)
      level = 430;
   else if ((features & FEAT_VIEWPORT_ARRAY) && glsl >= 410)
      level = 410;
   else if ((features & FEAT_SM5) && glsl >= 400)
      level = 400;

   char header[512];
   snprintf(header, sizeof(header), "#version %d core\n%s%s%s%s",
            level,
            (features & FEAT_SM5) && level < 400 ?
               "#extension GL_ARB_gpu_shader5 : require\n" : "",
            (features & FEAT_OES_GS) && !(features & FEAT_SM5) && level < 400 ?
               "#extension GL_OES_geometry_shader : require\n" : "",
            (features & FEAT_VIEWPORT_ARRAY) && level < 410 ?
               "#extension GL_ARB_viewport_array : require\n" : "",
            (features & FEAT_FRAG_LAYER_VP) && level < 430 ?
               "#extension GL_ARB_fragment_layer_viewport : require\n" : "");

   GLuint program = glCreateProgram();
   if (!program) {
      fail("glCreateProgram failed");
      return 0;
   }
   if (!attach(program, GL_VERTEX_SHADER, header, vs) ||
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

static const char basic_expand_vs[] =
   "layout(location=0) in vec2 pos;\n"
   "layout(location=1) in uint v_r;\n"
   "out uint vs_r;\n"
   "void main() {\n"
   "   gl_Position = vec4(pos, 0.0, 1.0);\n"
   "   vs_r = v_r;\n"
   "}\n";

static const char basic_expand_gs[] =
   "layout(points) in;\n"
   "layout(triangle_strip, max_vertices = 4) out;\n"
   "in uint vs_r[];\n"
   "flat out uint gs_r;\n"
   "flat out int gs_prim_id;\n"
   "out vec2 gs_uv;\n"
   "void main() {\n"
   "   const vec2 offs[4] = vec2[4](\n"
   "      vec2(-0.1875, -0.75),\n"
   "      vec2( 0.1875, -0.75),\n"
   "      vec2(-0.1875,  0.75),\n"
   "      vec2( 0.1875,  0.75)\n"
   "   );\n"
   "   const vec2 uvs[4] = vec2[4](\n"
   "      vec2(0.0, 0.0),\n"
   "      vec2(1.0, 0.0),\n"
   "      vec2(0.0, 1.0),\n"
   "      vec2(1.0, 1.0)\n"
   "   );\n"
   "   vec4 center = gl_in[0].gl_Position;\n"
   "   for (int i = 0; i < 4; ++i) {\n"
   "      gl_Position = vec4(center.xy + offs[i], 0.0, 1.0);\n"
   "      gs_r = vs_r[0];\n"
   "      gs_prim_id = gl_PrimitiveIDIn;\n"
   "      gs_uv = uvs[i];\n"
   "      EmitVertex();\n"
   "   }\n"
   "   EndPrimitive();\n"
   "}\n";

static const char basic_expand_fs[] =
   "flat in uint gs_r;\n"
   "flat in int gs_prim_id;\n"
   "in vec2 gs_uv;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   uint qx = gs_uv.x >= 0.5 ? 1u : 0u;\n"
   "   uint qy = gs_uv.y >= 0.5 ? 1u : 0u;\n"
   "   uint g = uint(gs_prim_id + 1) * 51u;\n"
   "   uint b = (qx + 2u * qy + 1u) * 60u;\n"
   "   result = vec4(float(gs_r), float(g), float(b), 255.0) / 255.0;\n"
   "}\n";

static bool
gs_basic_expand(void)
{
   enum { W = 64, H = 16 };
   struct vertex {
      float x, y;
      uint32_t r;
   };
   const struct vertex pts[4] = {
      {-0.75f, 0.0f, 37u},
      {-0.25f, 0.0f, 91u},
      { 0.25f, 0.0f, 163u},
      { 0.75f, 0.0f, 229u}
   };
   struct target target = {0};
   GLuint vbo = 0, p = 0;
   rgba pixels[H][W];
   bool ok = false;

   p = make_program(basic_expand_vs, basic_expand_gs, basic_expand_fs,
                    0, 0, NULL, 0);
   if (!p || !create_target(&target, GL_RGBA8, 0, W, H))
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(pts), pts, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(pts[0]), NULL);
   glEnableVertexAttribArray(1);
   glVertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(pts[0]),
                          (const void *)offsetof(struct vertex, r));

   glUseProgram(p);
   glDrawArrays(GL_POINTS, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("gs_basic_expand draw/read"))
      goto done;

   for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
         int q = x / 16;
         int lx = x % 16;
         rgba want = {0, 0, 0, 0};
         if (lx >= 2 && lx < 14 && y >= 2 && y < 14) {
            uint8_t qx = lx >= 8 ? 1 : 0;
            uint8_t qy = y >= 8 ? 1 : 0;
            want[0] = (uint8_t)pts[q].r;
            want[1] = (uint8_t)((q + 1) * 51);
            want[2] = (uint8_t)((qx + 2 * qy + 1) * 60);
            want[3] = 255;
         }
         if (!pixel_equal("gs_basic_expand", x, y, pixels[y][x], want))
            goto done;
      }
   }
   printf("  4 points expanded to 4 quads (12x12 inside 16x16 tiles), exact match\n");
   ok = true;

done:
   glDisableVertexAttribArray(0);
   glDisableVertexAttribArray(1);
   glDeleteBuffers(1, &vbo);
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static const char adj_vs[] =
   "layout(location=0) in vec2 pos;\n"
   "layout(location=1) in uint v_id;\n"
   "layout(location=2) in uvec4 v_color;\n"
   "out uint vs_id;\n"
   "out uvec4 vs_color;\n"
   "void main() {\n"
   "   gl_Position = vec4(pos, 0.0, 1.0);\n"
   "   vs_id = v_id;\n"
   "   vs_color = v_color;\n"
   "}\n";

static const char adj_lines_gs[] =
   "layout(lines_adjacency) in;\n"
   "layout(triangle_strip, max_vertices = 4) out;\n"
   "in uint vs_id[];\n"
   "in uvec4 vs_color[];\n"
   "flat out uvec4 out_c[4];\n"
   "flat out uvec4 out_ids;\n"
   "flat out uvec4 out_meta;\n"
   "uniform int y_base;\n"
   "void main() {\n"
   "   uint pos_mask = 0u;\n"
   "   for (int k = 0; k < 4; ++k) {\n"
   "      out_c[k] = vs_color[k];\n"
   "      int q = int(round(gl_in[k].gl_Position.x * 8.0));\n"
   "      if (q == k + 1)\n"
   "         pos_mask |= (1u << uint(k));\n"
   "   }\n"
   "   out_ids = uvec4(vs_id[0], vs_id[1], vs_id[2], vs_id[3]);\n"
   "   out_meta = uvec4(pos_mask, uint(gl_PrimitiveIDIn), 0xA5u, 0x5Au);\n"
   "   float y0 = (float(y_base + gl_PrimitiveIDIn) / 8.0) * 2.0 - 1.0;\n"
   "   float y1 = (float(y_base + gl_PrimitiveIDIn + 1) / 8.0) * 2.0 - 1.0;\n"
   "   gl_Position = vec4(-1.0, y0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4( 1.0, y0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4(-1.0, y1, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4( 1.0, y1, 0.0, 1.0); EmitVertex();\n"
   "   EndPrimitive();\n"
   "}\n";

static const char adj_lines_fs[] =
   "flat in uvec4 out_c[4];\n"
   "flat in uvec4 out_ids;\n"
   "flat in uvec4 out_meta;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   int x = int(gl_FragCoord.x);\n"
   "   uvec4 v = uvec4(0u);\n"
   "   switch (x) {\n"
   "   case 0: v = out_c[0]; break;\n"
   "   case 1: v = out_c[1]; break;\n"
   "   case 2: v = out_c[2]; break;\n"
   "   case 3: v = out_c[3]; break;\n"
   "   case 6: v = out_ids; break;\n"
   "   case 7: v = out_meta; break;\n"
   "   default: v = uvec4(11u, 22u, 33u, 255u); break;\n"
   "   }\n"
   "   result = vec4(v) / 255.0;\n"
   "}\n";

static const char adj_tris_gs[] =
   "layout(triangles_adjacency) in;\n"
   "layout(triangle_strip, max_vertices = 4) out;\n"
   "in uint vs_id[];\n"
   "in uvec4 vs_color[];\n"
   "flat out uvec4 out_c[6];\n"
   "flat out uvec4 out_ids;\n"
   "flat out uvec4 out_meta;\n"
   "uniform int y_base;\n"
   "void main() {\n"
   "   uint pos_mask = 0u;\n"
   "   for (int k = 0; k < 6; ++k) {\n"
   "      out_c[k] = vs_color[k];\n"
   "      int q = int(round(gl_in[k].gl_Position.x * 8.0));\n"
   "      if (q == k + 1)\n"
   "         pos_mask |= (1u << uint(k));\n"
   "   }\n"
   "   out_ids = uvec4(vs_id[0], vs_id[1], vs_id[2], vs_id[3]);\n"
   "   out_meta = uvec4(vs_id[4], vs_id[5], pos_mask, uint(gl_PrimitiveIDIn));\n"
   "   float y0 = (float(y_base + gl_PrimitiveIDIn) / 8.0) * 2.0 - 1.0;\n"
   "   float y1 = (float(y_base + gl_PrimitiveIDIn + 1) / 8.0) * 2.0 - 1.0;\n"
   "   gl_Position = vec4(-1.0, y0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4( 1.0, y0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4(-1.0, y1, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4( 1.0, y1, 0.0, 1.0); EmitVertex();\n"
   "   EndPrimitive();\n"
   "}\n";

static const char adj_tris_fs[] =
   "flat in uvec4 out_c[6];\n"
   "flat in uvec4 out_ids;\n"
   "flat in uvec4 out_meta;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   int x = int(gl_FragCoord.x);\n"
   "   uvec4 v = uvec4(0u);\n"
   "   switch (x) {\n"
   "   case 0: v = out_c[0]; break;\n"
   "   case 1: v = out_c[1]; break;\n"
   "   case 2: v = out_c[2]; break;\n"
   "   case 3: v = out_c[3]; break;\n"
   "   case 4: v = out_c[4]; break;\n"
   "   case 5: v = out_c[5]; break;\n"
   "   case 6: v = out_ids; break;\n"
   "   case 7: v = out_meta; break;\n"
   "   default: v = uvec4(0u); break;\n"
   "   }\n"
   "   result = vec4(v) / 255.0;\n"
   "}\n";

struct adj_vertex {
   float x, y;
   uint32_t id;
   rgba color;
};

static void
fill_adj_verts(struct adj_vertex *v, int prims, int per_prim, uint32_t seed)
{
   for (int p = 0; p < prims; ++p) {
      for (int k = 0; k < per_prim; ++k) {
         int i = p * per_prim + k;
         uint32_t id = seed + (uint32_t)(p * 16 + k * 2 + 1);
         v[i].x = (float)(k + 1) / 8.0f;
         v[i].y = 0.0f;
         v[i].id = id;
         v[i].color[0] = (uint8_t)((id * 11u + 5u) & 0xffu);
         v[i].color[1] = (uint8_t)((seed * 7u + (uint32_t)p * 53u + (uint32_t)k * 31u) & 0xffu);
         v[i].color[2] = (uint8_t)((251u - id * 9u) & 0xffu);
         v[i].color[3] = (uint8_t)(128u + (uint32_t)(k * 19 + p * 7));
      }
   }
}

static void
bind_adj_vbo(GLuint vbo)
{
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct adj_vertex), NULL);
   glEnableVertexAttribArray(1);
   glVertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(struct adj_vertex),
                          (const void *)offsetof(struct adj_vertex, id));
   glEnableVertexAttribArray(2);
   glVertexAttribIPointer(2, 4, GL_UNSIGNED_BYTE, sizeof(struct adj_vertex),
                          (const void *)offsetof(struct adj_vertex, color));
}

static bool
check_adj_rows(const char *label, const rgba pixels[8][8], int y_base, int prims,
               int per_prim, const struct adj_vertex *verts,
               const uint16_t *indices)
{
   for (int p = 0; p < prims; ++p) {
      int y = y_base + p;
      const struct adj_vertex *pv[6];
      for (int k = 0; k < per_prim; ++k) {
         int idx = p * per_prim + k;
         pv[k] = &verts[indices ? indices[idx] : idx];
      }
      for (int x = 0; x < 8; ++x) {
         rgba want;
         if (x < per_prim) {
            memcpy(want, pv[x]->color, sizeof(rgba));
         } else if (x < 6) {
            want[0] = 11; want[1] = 22; want[2] = 33; want[3] = 255;
         } else if (x == 6) {
            want[0] = (uint8_t)pv[0]->id;
            want[1] = (uint8_t)pv[1]->id;
            want[2] = (uint8_t)pv[2]->id;
            want[3] = (uint8_t)pv[3]->id;
         } else if (per_prim == 4) {
            want[0] = 0x0f;
            want[1] = (uint8_t)p;
            want[2] = 0xa5;
            want[3] = 0x5a;
         } else {
            want[0] = (uint8_t)pv[4]->id;
            want[1] = (uint8_t)pv[5]->id;
            want[2] = 0x3f;
            want[3] = (uint8_t)p;
         }
         if (!pixel_equal(label, x, y, pixels[y][x], want))
            return false;
      }
   }
   return true;
}

static bool
gs_adjacency_prims(void)
{
   struct target target = {0};
   GLuint p_lines = 0, p_tris = 0, vbo[4] = {0}, ebo[2] = {0};
   struct adj_vertex la_arr[8], la_idx_src[8], ta_arr[12], ta_idx_src[12];
   const uint16_t la_idx[8] = {5, 1, 7, 3, 2, 6, 0, 4};
   const uint16_t ta_idx[12] = {10, 2, 6, 0, 8, 4, 3, 11, 1, 9, 5, 7};
   struct adj_vertex la_perm[8], ta_perm[12];
   rgba pixels[8][8];
   bool ok = false;

   p_lines = make_program(adj_vs, adj_lines_gs, adj_lines_fs, 0, 0, NULL, 0);
   p_tris = make_program(adj_vs, adj_tris_gs, adj_tris_fs, 0, 0, NULL, 0);
   if (!p_lines || !p_tris || !create_target(&target, GL_RGBA8, 0, 8, 8))
      goto done;

   fill_adj_verts(la_arr, 2, 4, 1);
   fill_adj_verts(la_perm, 2, 4, 33);
   for (int i = 0; i < 8; ++i)
      la_idx_src[la_idx[i]] = la_perm[i];

   fill_adj_verts(ta_arr, 2, 6, 65);
   fill_adj_verts(ta_perm, 2, 6, 97);
   for (int i = 0; i < 12; ++i)
      ta_idx_src[ta_idx[i]] = ta_perm[i];

   glGenBuffers(4, vbo);
   glGenBuffers(2, ebo);

   glBindBuffer(GL_ARRAY_BUFFER, vbo[0]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(la_arr), la_arr, GL_STATIC_DRAW);
   glBindBuffer(GL_ARRAY_BUFFER, vbo[1]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(la_idx_src), la_idx_src, GL_STATIC_DRAW);
   glBindBuffer(GL_ARRAY_BUFFER, vbo[2]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(ta_arr), ta_arr, GL_STATIC_DRAW);
   glBindBuffer(GL_ARRAY_BUFFER, vbo[3]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(ta_idx_src), ta_idx_src, GL_STATIC_DRAW);

   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[0]);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(la_idx), la_idx, GL_STATIC_DRAW);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[1]);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(ta_idx), ta_idx, GL_STATIC_DRAW);

   glUseProgram(p_lines);
   GLint la_y = glGetUniformLocation(p_lines, "y_base");
   bind_adj_vbo(vbo[0]);
   glUniform1i(la_y, 0);
   glDrawArrays(GL_LINES_ADJACENCY, 0, 8);

   bind_adj_vbo(vbo[1]);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[0]);
   glUniform1i(la_y, 2);
   glDrawElements(GL_LINES_ADJACENCY, 8, GL_UNSIGNED_SHORT, NULL);

   glUseProgram(p_tris);
   GLint ta_y = glGetUniformLocation(p_tris, "y_base");
   bind_adj_vbo(vbo[2]);
   glUniform1i(ta_y, 4);
   glDrawArrays(GL_TRIANGLES_ADJACENCY, 0, 12);

   bind_adj_vbo(vbo[3]);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[1]);
   glUniform1i(ta_y, 6);
   glDrawElements(GL_TRIANGLES_ADJACENCY, 12, GL_UNSIGNED_SHORT, NULL);

   glReadPixels(0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("gs_adjacency_prims draw/read"))
      goto done;

   if (!check_adj_rows("lines_adj arrays", pixels, 0, 2, 4, la_arr, NULL) ||
       !check_adj_rows("lines_adj indexed", pixels, 2, 2, 4, la_idx_src, la_idx) ||
       !check_adj_rows("tris_adj arrays", pixels, 4, 2, 6, ta_arr, NULL) ||
       !check_adj_rows("tris_adj indexed", pixels, 6, 2, 6, ta_idx_src, ta_idx))
      goto done;

   printf("  GL_LINES_ADJACENCY (4 verts) & GL_TRIANGLES_ADJACENCY (6 verts), arrays + indexed, exact order\n");
   ok = true;

done:
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
   glDisableVertexAttribArray(0);
   glDisableVertexAttribArray(1);
   glDisableVertexAttribArray(2);
   glDeleteBuffers(4, vbo);
   glDeleteBuffers(2, ebo);
   glUseProgram(0);
   glDeleteProgram(p_lines);
   glDeleteProgram(p_tris);
   destroy_target(&target);
   return ok;
}

static const char inv32_vs[] =
   "void main() {\n"
   "   gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "}\n";

static const char inv32_gs[] =
   "layout(points, invocations = 32) in;\n"
   "layout(triangle_strip, max_vertices = 4) out;\n"
   "flat out int gs_inv;\n"
   "flat out int gs_prim;\n"
   "void main() {\n"
   "   float x0 = (float(gl_InvocationID * 2) / 64.0) * 2.0 - 1.0;\n"
   "   float x1 = (float(gl_InvocationID * 2 + 2) / 64.0) * 2.0 - 1.0;\n"
   "   gs_inv = gl_InvocationID;\n"
   "   gs_prim = gl_PrimitiveIDIn;\n"
   "   gl_Position = vec4(x0, -1.0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4(x1, -1.0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4(x0,  1.0, 0.0, 1.0); EmitVertex();\n"
   "   gl_Position = vec4(x1,  1.0, 0.0, 1.0); EmitVertex();\n"
   "   EndPrimitive();\n"
   "}\n";

static const char inv32_fs[] =
   "flat in int gs_inv;\n"
   "flat in int gs_prim;\n"
   "out vec4 result;\n"
   "void main() {\n"
   "   if (gs_prim != 0) {\n"
   "      result = vec4(0.0);\n"
   "      return;\n"
   "   }\n"
   "   uint id = uint(gs_inv);\n"
   "   uint r = (id * 8u + 7u) & 0xffu;\n"
   "   uint g = (255u - id * 8u) & 0xffu;\n"
   "   uint b = (id * 37u + 91u) & 0xffu;\n"
   "   result = vec4(float(r), float(g), float(b), 255.0) / 255.0;\n"
   "}\n";

static bool
gs_invocations_32(void)
{
   if (!sm5 && !oes_gs) {
      puts("  [SKIP] GS invocations=32 requires GL 4.0, GL_ARB_gpu_shader5, or GL_OES_geometry_shader");
      return true;
   }
   GLint max_inv = 0;
   glGetIntegerv(GL_MAX_GEOMETRY_SHADER_INVOCATIONS, &max_inv);
   if (!check_gl("GL_MAX_GEOMETRY_SHADER_INVOCATIONS"))
      return false;
   if (max_inv < 32)
      return fail("GL_MAX_GEOMETRY_SHADER_INVOCATIONS = %d, expected >= 32", max_inv);

   enum { W = 64, H = 8 };
   struct target target = {0};
   GLuint p = 0;
   rgba pixels[H][W];
   bool ok = false;
   unsigned feats = sm5 ? FEAT_SM5 : FEAT_OES_GS;

   p = make_program(inv32_vs, inv32_gs, inv32_fs, feats, 0, NULL, 0);
   if (!p || !create_target(&target, GL_RGBA8, 0, W, H))
      goto done;

   glUseProgram(p);
   glDrawArrays(GL_POINTS, 0, 1);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   if (!check_gl("gs_invocations_32 draw/read"))
      goto done;

   for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
         uint32_t id = (uint32_t)(x / 2);
         rgba want = {
            (uint8_t)((id * 8u + 7u) & 0xffu),
            (uint8_t)((255u - id * 8u) & 0xffu),
            (uint8_t)((id * 37u + 91u) & 0xffu),
            255
         };
         if (!pixel_equal("gs_invocations_32", x, y, pixels[y][x], want))
            goto done;
      }
   }
   printf("  32 invocations verified across 64x8 target (max invocations = %d)\n",
          max_inv);
   ok = true;

done:
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static const char xfb_vs[] =
   "layout(location=0) in float val;\n"
   "out float vs_val;\n"
   "void main() {\n"
   "   gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "   vs_val = val;\n"
   "}\n";

static const char xfb_s0_gs[] =
   "layout(points) in;\n"
   "layout(points, max_vertices = 3) out;\n"
   "in float vs_val[];\n"
   "out vec4 xfb_out;\n"
   "void main() {\n"
   "   for (int j = 0; j < 3; ++j) {\n"
   "      gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "      xfb_out = vec4(float(gl_PrimitiveIDIn), float(j),\n"
   "                     vs_val[0] + float(j) * 0.5,\n"
   "                     vs_val[0] * 2.0 - float(j));\n"
   "      EmitVertex();\n"
   "      EndPrimitive();\n"
   "   }\n"
   "}\n";

static bool
check_xfb_stream0(void)
{
   const float input[4] = {1.0f, 10.0f, 20.0f, 30.0f};
   const char *vary = "xfb_out";
   enum { VERTS = 12, CAP_VERTS = 16 };
   float init_data[CAP_VERTS * 4];
   for (int i = 0; i < CAP_VERTS * 4; ++i)
      init_data[i] = -999.0f;

   GLuint p = 0, vbo = 0, xfb_buf = 0, q_gen = 0, q_wr = 0;
   bool ok = false;

   p = make_program(xfb_vs, xfb_s0_gs, NULL, 0, 1, &vary, GL_INTERLEAVED_ATTRIBS);
   if (!p)
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(input), input, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, sizeof(float), NULL);

   glGenBuffers(1, &xfb_buf);
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, xfb_buf);
   glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(init_data), init_data,
                GL_STREAM_READ);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, xfb_buf);

   glGenQueries(1, &q_gen);
   glGenQueries(1, &q_wr);

   glUseProgram(p);
   glEnable(GL_RASTERIZER_DISCARD);
   glBeginQuery(GL_PRIMITIVES_GENERATED, q_gen);
   glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q_wr);
   glBeginTransformFeedback(GL_POINTS);
   glDrawArrays(GL_POINTS, 0, 4);
   glEndTransformFeedback();
   glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
   glEndQuery(GL_PRIMITIVES_GENERATED);
   glDisable(GL_RASTERIZER_DISCARD);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);

   if (!check_gl("stream-0 GS XFB draw"))
      goto done;

   GLuint gen = 0, wr = 0;
   glGetQueryObjectuiv(q_gen, GL_QUERY_RESULT, &gen);
   glGetQueryObjectuiv(q_wr, GL_QUERY_RESULT, &wr);
   if (gen != VERTS || wr != VERTS) {
      fail("stream-0 XFB queries got gen=%u written=%u, expected %d", gen, wr, VERTS);
      goto done;
   }

   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, xfb_buf);
   const float *got = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0,
                                       sizeof(init_data), GL_MAP_READ_BIT);
   if (!got) {
      fail("stream-0 XFB map failed (0x%04x)", glGetError());
      goto done;
   }
   bool match = true;
   for (int pr = 0; match && pr < 4; ++pr) {
      for (int j = 0; match && j < 3; ++j) {
         int v = pr * 3 + j;
         float want[4] = {
            (float)pr, (float)j,
            input[pr] + (float)j * 0.5f,
            input[pr] * 2.0f - (float)j
         };
         for (int c = 0; c < 4; ++c) {
            if (got[v * 4 + c] != want[c]) {
               match = fail("stream-0 XFB vert %d comp %d got %g, expected %g",
                            v, c, got[v * 4 + c], want[c]);
               break;
            }
         }
      }
   }
   for (int i = VERTS * 4; match && i < CAP_VERTS * 4; ++i) {
      if (got[i] != -999.0f)
         match = fail("stream-0 XFB overflow sentinel[%d] got %g", i, got[i]);
   }
   if (!glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER)) {
      fail("stream-0 XFB unmap failed");
      goto done;
   }
   if (!match)
      goto done;
   printf("  stream-0 GS XFB: %u primitives generated/written, 12x4 floats exact\n", gen);
   ok = true;

done:
   glDisable(GL_RASTERIZER_DISCARD);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
   glDisableVertexAttribArray(0);
   glDeleteQueries(1, &q_gen);
   glDeleteQueries(1, &q_wr);
   glDeleteBuffers(1, &vbo);
   glDeleteBuffers(1, &xfb_buf);
   glUseProgram(0);
   glDeleteProgram(p);
   return ok;
}

static const char xfb_4s_gs[] =
   "layout(points) in;\n"
   "layout(points, max_vertices = 16) out;\n"
   "in float vs_val[];\n"
   "layout(stream = 0) out vec4 s0_out;\n"
   "layout(stream = 1) out vec4 s1_out;\n"
   "layout(stream = 2) out vec4 s2_out;\n"
   "layout(stream = 3) out vec4 s3_out;\n"
   "void main() {\n"
   "   float pid = float(gl_PrimitiveIDIn);\n"
   "   float b = vs_val[0];\n"
   "   gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "   s0_out = vec4(0.0, pid, 0.0, b + 0.0);\n"
   "   EmitStreamVertex(0);\n"
   "   EndStreamPrimitive(0);\n"
   "   for (int j = 0; j < 2; ++j) {\n"
   "      gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "      s1_out = vec4(1.0, pid, float(j), b + float(j) * 0.5 + 10.0);\n"
   "      EmitStreamVertex(1);\n"
   "      EndStreamPrimitive(1);\n"
   "   }\n"
   "   for (int j = 0; j < 3; ++j) {\n"
   "      gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "      s2_out = vec4(2.0, pid, float(j), b + float(j) * 0.5 + 20.0);\n"
   "      EmitStreamVertex(2);\n"
   "      EndStreamPrimitive(2);\n"
   "   }\n"
   "   for (int j = 0; j < 4; ++j) {\n"
   "      gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
   "      s3_out = vec4(3.0, pid, float(j), b + float(j) * 0.5 + 30.0);\n"
   "      EmitStreamVertex(3);\n"
   "      EndStreamPrimitive(3);\n"
   "   }\n"
   "}\n";

static bool
check_xfb_4streams(void)
{
   GLint max_streams = 0, max_bufs = 0;
   glGetIntegerv(GL_MAX_VERTEX_STREAMS, &max_streams);
   glGetIntegerv(GL_MAX_TRANSFORM_FEEDBACK_BUFFERS, &max_bufs);
   if (!check_gl("XFB4 limits"))
      return false;
   if (max_streams < 4 || max_bufs < 4)
      return fail("XFB4 requires >=4 streams and buffers (got %d, %d)",
                  max_streams, max_bufs);

   const float input[3] = {5.0f, 15.0f, 25.0f};
   const int per_prim[4] = {1, 2, 3, 4};
   const int expected_prims[4] = {3, 6, 9, 12};
   const char *varyings[] = {
      "s0_out", "gl_NextBuffer",
      "s1_out", "gl_NextBuffer",
      "s2_out", "gl_NextBuffer",
      "s3_out"
   };
   enum { CAP_VERTS = 16 };
   float init_data[CAP_VERTS * 4];
   for (int i = 0; i < CAP_VERTS * 4; ++i)
      init_data[i] = -777.0f;

   GLuint p = 0, vbo = 0, bufs[4] = {0}, small_buf = 0;
   GLuint q_gen[4] = {0}, q_wr[4] = {0}, q_ov = 0, q_sov[4] = {0};
   bool ok = false;

   p = make_program(xfb_vs, xfb_4s_gs, NULL, FEAT_SM5,
                    (GLsizei)COUNT(varyings), varyings, GL_INTERLEAVED_ATTRIBS);
   if (!p)
      goto done;

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(input), input, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, sizeof(float), NULL);

   glGenBuffers(4, bufs);
   for (int s = 0; s < 4; ++s) {
      glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, bufs[s]);
      glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(init_data), init_data,
                   GL_STREAM_READ);
      glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, s, bufs[s]);
   }
   glGenQueries(4, q_gen);
   glGenQueries(4, q_wr);
   if (xfb_overflow) {
      glGenQueries(1, &q_ov);
      glGenQueries(4, q_sov);
   }

   glUseProgram(p);
   glEnable(GL_RASTERIZER_DISCARD);
   for (int s = 0; s < 4; ++s) {
      glBeginQueryIndexed(GL_PRIMITIVES_GENERATED, s, q_gen[s]);
      glBeginQueryIndexed(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, s, q_wr[s]);
      if (xfb_overflow)
         glBeginQueryIndexed(GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW_ARB, s, q_sov[s]);
   }
   if (xfb_overflow)
      glBeginQuery(GL_TRANSFORM_FEEDBACK_OVERFLOW_ARB, q_ov);

   glBeginTransformFeedback(GL_POINTS);
   glDrawArrays(GL_POINTS, 0, 3);
   glEndTransformFeedback();

   if (xfb_overflow)
      glEndQuery(GL_TRANSFORM_FEEDBACK_OVERFLOW_ARB);
   for (int s = 0; s < 4; ++s) {
      if (xfb_overflow)
         glEndQueryIndexed(GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW_ARB, s);
      glEndQueryIndexed(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, s);
      glEndQueryIndexed(GL_PRIMITIVES_GENERATED, s);
   }
   glDisable(GL_RASTERIZER_DISCARD);
   for (int s = 0; s < 4; ++s)
      glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, s, 0);

   if (!check_gl("4-stream GS XFB draw"))
      goto done;

   for (int s = 0; s < 4; ++s) {
      GLuint gen = 0, wr = 0;
      glGetQueryObjectuiv(q_gen[s], GL_QUERY_RESULT, &gen);
      glGetQueryObjectuiv(q_wr[s], GL_QUERY_RESULT, &wr);
      if (gen != (GLuint)expected_prims[s] || wr != (GLuint)expected_prims[s]) {
         fail("XFB4 stream %d queries got gen=%u written=%u, expected %d",
              s, gen, wr, expected_prims[s]);
         goto done;
      }
      if (xfb_overflow) {
         GLuint sov = 1;
         glGetQueryObjectuiv(q_sov[s], GL_QUERY_RESULT, &sov);
         if (sov != 0) {
            fail("XFB4 stream %d unexpected stream overflow=%u", s, sov);
            goto done;
         }
      }
   }
   if (xfb_overflow) {
      GLuint ov = 1;
      glGetQueryObjectuiv(q_ov, GL_QUERY_RESULT, &ov);
      if (ov != 0) {
         fail("XFB4 unexpected overflow=%u", ov);
         goto done;
      }
   }

   for (int s = 0; s < 4; ++s) {
      glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, bufs[s]);
      const float *got = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0,
                                          sizeof(init_data), GL_MAP_READ_BIT);
      if (!got) {
         fail("XFB4 stream %d map failed (0x%04x)", s, glGetError());
         goto done;
      }
      bool match = true;
      int idx = 0;
      for (int pr = 0; match && pr < 3; ++pr) {
         for (int j = 0; match && j < per_prim[s]; ++j, ++idx) {
            float want[4] = {
               (float)s, (float)pr, (float)j,
               input[pr] + (float)j * 0.5f + (float)(s * 10)
            };
            for (int c = 0; c < 4; ++c) {
               if (got[idx * 4 + c] != want[c]) {
                  match = fail("XFB4 stream %d vert %d comp %d got %g, expected %g",
                               s, idx, c, got[idx * 4 + c], want[c]);
                  break;
               }
            }
         }
      }
      for (int i = expected_prims[s] * 4; match && i < CAP_VERTS * 4; ++i) {
         if (got[i] != -777.0f)
            match = fail("XFB4 stream %d sentinel[%d] got %g", s, i, got[i]);
      }
      if (!glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER)) {
         fail("XFB4 stream %d unmap failed", s);
         goto done;
      }
      if (!match)
         goto done;
   }

   if (xfb_overflow) {
      glGenBuffers(1, &small_buf);
      glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, small_buf);
      glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 2 * 4 * sizeof(float), NULL,
                   GL_STREAM_READ);
      for (int s = 0; s < 4; ++s)
         glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, s,
                          s == 2 ? small_buf : bufs[s]);

      glEnable(GL_RASTERIZER_DISCARD);
      for (int s = 0; s < 4; ++s) {
         glBeginQueryIndexed(GL_PRIMITIVES_GENERATED, s, q_gen[s]);
         glBeginQueryIndexed(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, s, q_wr[s]);
         glBeginQueryIndexed(GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW_ARB, s, q_sov[s]);
      }
      glBeginQuery(GL_TRANSFORM_FEEDBACK_OVERFLOW_ARB, q_ov);

      glBeginTransformFeedback(GL_POINTS);
      glDrawArrays(GL_POINTS, 0, 3);
      glEndTransformFeedback();

      glEndQuery(GL_TRANSFORM_FEEDBACK_OVERFLOW_ARB);
      for (int s = 0; s < 4; ++s) {
         glEndQueryIndexed(GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW_ARB, s);
         glEndQueryIndexed(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, s);
         glEndQueryIndexed(GL_PRIMITIVES_GENERATED, s);
      }
      glDisable(GL_RASTERIZER_DISCARD);
      for (int s = 0; s < 4; ++s)
         glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, s, 0);

      if (!check_gl("XFB4 overflow query pass"))
         goto done;

      GLuint ov = 0, gen2 = 0, wr2 = 0;
      glGetQueryObjectuiv(q_ov, GL_QUERY_RESULT, &ov);
      glGetQueryObjectuiv(q_gen[2], GL_QUERY_RESULT, &gen2);
      glGetQueryObjectuiv(q_wr[2], GL_QUERY_RESULT, &wr2);
      if (ov != 1 || gen2 != (GLuint)expected_prims[2] || wr2 != 2) {
         fail("XFB4 overflow pass got ov=%u gen2=%u wr2=%u, expected 1 %d 2",
              ov, gen2, wr2, expected_prims[2]);
         goto done;
      }
      for (int s = 0; s < 4; ++s) {
         GLuint sov = 0;
         glGetQueryObjectuiv(q_sov[s], GL_QUERY_RESULT, &sov);
         GLuint want = (s == 2) ? 1u : 0u;
         if (sov != want) {
            fail("XFB4 overflow pass stream %d sov=%u, expected %u", s, sov, want);
            goto done;
         }
      }
   } else {
      puts("  [SKIP] GL_TRANSFORM_FEEDBACK_OVERFLOW requires GL 4.6 or GL_ARB_transform_feedback_overflow_query");
   }

   printf("  4-stream GS XFB: streams (3,6,9,12) exact, indexed queries%s verified\n",
          xfb_overflow ? " + overflow" : "");
   ok = true;

done:
   glDisable(GL_RASTERIZER_DISCARD);
   for (int s = 0; s < 4; ++s)
      glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, s, 0);
   glDisableVertexAttribArray(0);
   glDeleteQueries(4, q_gen);
   glDeleteQueries(4, q_wr);
   if (q_ov)
      glDeleteQueries(1, &q_ov);
   if (q_sov[0])
      glDeleteQueries(4, q_sov);
   glDeleteBuffers(1, &vbo);
   glDeleteBuffers(4, bufs);
   if (small_buf)
      glDeleteBuffers(1, &small_buf);
   glUseProgram(0);
   glDeleteProgram(p);
   return ok;
}

static bool
gs_xfb_4streams(void)
{
   if (!check_xfb_stream0())
      return false;
   if (xfb3 && sm5)
      return check_xfb_4streams();
   puts("  [SKIP] 4-stream XFB requires GL_ARB_transform_feedback3 and (GL 4.0 or GL_ARB_gpu_shader5)");
   return true;
}

static const char vp_vs[] =
   "void main() {\n"
   "   int v = gl_VertexID % 3;\n"
   "   vec2 p = vec2((v << 1) & 2, v & 2);\n"
   "   gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0);\n"
   "}\n";

static const char vp_gs[] =
   "layout(triangles) in;\n"
   "layout(triangle_strip, max_vertices = 3) out;\n"
   "void main() {\n"
   "   for (int i = 0; i < 3; ++i) {\n"
   "      gl_Position = gl_in[i].gl_Position;\n"
   "      gl_ViewportIndex = gl_PrimitiveIDIn;\n"
   "      gl_Layer = 0;\n"
   "      EmitVertex();\n"
   "   }\n"
   "   EndPrimitive();\n"
   "}\n";

static const char vp_fs[] =
   "out vec4 result;\n"
   "void main() {\n"
   "   uint r = uint(gl_ViewportIndex) * 16u + 7u;\n"
   "   uint g = uint(15 - gl_ViewportIndex) * 16u + 3u;\n"
   "   uint b = (gl_Layer == 0) ? 200u : (uint(gl_Layer) * 32u + 17u);\n"
   "   result = vec4(float(r), float(g), float(b), 255.0) / 255.0;\n"
   "}\n";

static bool
viewport_array_16_and_fs_idx(void)
{
   if (!viewport_array || !frag_layer_vp) {
      puts("  [SKIP] requires GL_ARB_viewport_array and GL_ARB_fragment_layer_viewport");
      return true;
   }
   GLint max_vp = 0;
   glGetIntegerv(GL_MAX_VIEWPORTS, &max_vp);
   if (!check_gl("GL_MAX_VIEWPORTS"))
      return false;
   if (max_vp < 16)
      return fail("GL_MAX_VIEWPORTS = %d, expected >= 16", max_vp);

   enum { W = 256, H = 64, N = 16 };
   struct target target = {0};
   GLuint p = 0;
   rgba *color = NULL;
   float *depth = NULL;
   bool ok = false;

   GLint sc_x[N], sc_y[N], sc_w[N], sc_h[N];
   double znear[N], zfar[N], zmid[N];
   for (int i = 0; i < N; ++i) {
      sc_x[i] = i * 16 + 2;
      sc_y[i] = 4 + (i % 4) * 4;
      sc_w[i] = 12;
      sc_h[i] = 40 - (i % 4) * 4;
      znear[i] = 0.05 + i * 0.02;
      zfar[i] = 0.45 + i * 0.03;
      zmid[i] = 0.5 * (znear[i] + zfar[i]);
   }

   color = malloc((size_t)W * H * sizeof(*color));
   depth = malloc((size_t)W * H * sizeof(*depth));
   if (!color || !depth) {
      fail("out of memory");
      goto done;
   }

   p = make_program(vp_vs, vp_gs, vp_fs,
                    FEAT_VIEWPORT_ARRAY | FEAT_FRAG_LAYER_VP, 0, NULL, 0);
   if (!p || !create_target(&target, GL_RGBA8, GL_DEPTH_COMPONENT24, W, H))
      goto done;

   glDisable(GL_SCISSOR_TEST);
   glClearColor(10.0f / 255.0f, 20.0f / 255.0f, 30.0f / 255.0f, 1.0f);
   glClearDepth(1.0);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

   for (int i = 0; i < N; ++i) {
      glViewportIndexedf((GLuint)i, (float)(i * 16), 0.0f, 16.0f, 64.0f);
      glScissorIndexed((GLuint)i, sc_x[i], sc_y[i], sc_w[i], sc_h[i]);
      glDepthRangeIndexed((GLuint)i, znear[i], zfar[i]);
   }
   glEnable(GL_SCISSOR_TEST);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);

   glUseProgram(p);
   glDrawArrays(GL_TRIANGLES, 0, N * 3);

   glDisable(GL_SCISSOR_TEST);
   glDisable(GL_DEPTH_TEST);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, color);
   glReadPixels(0, 0, W, H, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
   if (!check_gl("viewport_array_16 draw/read"))
      goto done;

   const rgba clear_col = {10, 20, 30, 255};
   for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
         int tile = x / 16;
         bool inside = x >= sc_x[tile] && x < sc_x[tile] + sc_w[tile] &&
                       y >= sc_y[tile] && y < sc_y[tile] + sc_h[tile];
         size_t off = (size_t)y * W + (size_t)x;
         rgba want;
         float want_z;
         if (inside) {
            want[0] = (uint8_t)(tile * 16 + 7);
            want[1] = (uint8_t)((15 - tile) * 16 + 3);
            want[2] = 200;
            want[3] = 255;
            want_z = (float)zmid[tile];
         } else {
            memcpy(want, clear_col, sizeof(rgba));
            want_z = 1.0f;
         }
         if (!pixel_equal("viewport_array_16", x, y, color[off], want))
            goto done;
         if (!(fabsf(depth[off] - want_z) <= 1.0e-4f)) {
            fail("viewport_array_16 depth (%d,%d) tile %d got %g, expected %g",
                 x, y, tile, depth[off], want_z);
            goto done;
         }
      }
   }
   printf("  16 viewports, 16 scissors, 16 depth ranges, FS gl_ViewportIndex/gl_Layer exact (max=%d)\n",
          max_vp);
   ok = true;

done:
   glDisable(GL_SCISSOR_TEST);
   glDisable(GL_DEPTH_TEST);
   free(color);
   free(depth);
   glUseProgram(0);
   glDeleteProgram(p);
   destroy_target(&target);
   return ok;
}

static const struct {
   const char *name;
   bool (*run)(void);
} tests[] = {
   {"gs_basic_expand", gs_basic_expand},
   {"gs_adjacency_prims", gs_adjacency_prims},
   {"gs_invocations_32", gs_invocations_32},
   {"gs_xfb_4streams", gs_xfb_4streams},
   {"viewport_array_16_and_fs_idx", viewport_array_16_and_fs_idx}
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
