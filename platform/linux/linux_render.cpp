#include "platform/linux/linux_render.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <cstdio>
#include <string_view>

#include "core/log.h"
#include "platform/linux/linux_clip_pool.h"
#include "platform/linux/linux_util.h"

#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

using namespace core::log;  // Log(...) 与 Win 端保持同形

namespace linuxrender {

namespace {

// GL 的 NDC 里 y=1 是顶部；压扁时底部固定（y=-1 不动），顶部从 1 下压到 2*scaleY-1。
constexpr std::string_view kVS = R"(#version 120
attribute vec2 aPos;
uniform float uScaleY;
uniform float uFlip;
varying vec2 vUv;
void main() {
  vUv = vec2(aPos.x * 0.5 + 0.5, 0.5 - aPos.y * 0.5);
  // 镜像动作只翻纹理坐标，几何保持不动。
  if (uFlip > 0.5) vUv.x = 1.0 - vUv.x;
  vec2 p = aPos;
  // 底部固定、顶部往下压（和 Windows 端一致）。
  p.y = p.y * uScaleY - (1.0 - uScaleY);
  gl_Position = vec4(p, 0.0, 1.0);
}
)";

constexpr std::string_view kFS = R"(#version 120
uniform sampler2D uTex;
uniform float uDebugMask;
varying vec2 vUv;
void main() {
  vec4 c = texture2D(uTex, vUv);
  vec4 outColor = vec4(c.rgb * c.a, c.a);
  if (uDebugMask > 0.5) {
    outColor = mix(outColor, vec4(1.0, 0.0, 0.0, 1.0), 0.35 * c.a);
  }
  gl_FragColor = outColor;
}
)";

}  // namespace

GLuint CompileShader(GLenum type, std::string_view src) {
  const GLuint sh = glCreateShader(type);
  const GLchar* src_ptr = src.data();
  const GLint src_len = static_cast<GLint>(src.size());
  glShaderSource(sh, 1, &src_ptr, &src_len);
  glCompileShader(sh);
  GLint ok = 0;
  glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (ok == 0) {
    char buf[1024]{};
    glGetShaderInfoLog(sh, sizeof(buf), nullptr, buf);
    Log("shader compile failed: {}", buf);
    glDeleteShader(sh);
    return 0;
  }
  return sh;
}

GLuint BuildProgram() {
  const GLuint vs = CompileShader(GL_VERTEX_SHADER, kVS);
  const GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kFS);
  if (vs == 0 || fs == 0) {
    if (vs != 0) glDeleteShader(vs);
    if (fs != 0) glDeleteShader(fs);
    return 0;
  }
  const GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  // attach 后 program 持有引用，可立即释放本侧的 shader 对象。
  glDeleteShader(vs);
  glDeleteShader(fs);
  glBindAttribLocation(prog, 0, "aPos");
  glLinkProgram(prog);
  GLint ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (ok == 0) {
    char buf[1024]{};
    glGetProgramInfoLog(prog, sizeof(buf), nullptr, buf);
    Log("program link failed: {}", buf);
    glDeleteProgram(prog);
    return 0;
  }
  return prog;
}

// 有合成器：32 位 ARGB 窗口，靠 alpha 混合透明。
// 无合成器：24 位窗口 + ShapeBounding 裁剪（硬边，但能显示）。
bool InitVisual() {
  // 合成器 selection 名随 screen 变化：多显示器环境下不能写死 S0。
  char cm_name[32] = {};
  std::snprintf(cm_name, sizeof(cm_name), "_NET_WM_CM_S%d", g_screen);
  const Atom cm = XInternAtom(g_dpy, cm_name, False);
  g_hasCompositor = (cm != None) && (XGetSelectionOwner(g_dpy, cm) != None);
  // _NET_SUPPORTING_WM_CHECK 是 root 上的 window 属性，不是 selection。
  const Atom wm = XInternAtom(g_dpy, "_NET_SUPPORTING_WM_CHECK", False);
  Atom type = None;
  int format = 0;
  unsigned long n = 0;
  unsigned long after = 0;
  unsigned char* raw = nullptr;
  const Status st = XGetWindowProperty(g_dpy, g_root, wm, 0, 1, False,
                                       XA_WINDOW, &type, &format, &n, &after,
                                       &raw);
  linuxutil::XPropertyPtr data(raw);
  if (st == Success && data != nullptr) g_hasWm = true;
  Log("compositor: {} wm: {}", g_hasCompositor ? 1 : 0, g_hasWm ? 1 : 0);

  // 必须用 FBConfig 显式要求 alpha 通道：XMatchVisualInfo 只按 visual 深度
  // 挑选，GLX 并不保证 32 位 visual 的 framebuffer 真的带 8 位 alpha。
  // 缺 alpha 时透明区会被写成不透明黑，在合成器下表现为整块黑色背景。
  const int fbAttribs[] = {GLX_X_RENDERABLE, True,
                           GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
                           GLX_RENDER_TYPE,   GLX_RGBA_BIT,
                           GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
                           GLX_RED_SIZE,      8,
                           GLX_GREEN_SIZE,    8,
                           GLX_BLUE_SIZE,     8,
                           GLX_ALPHA_SIZE,    g_hasCompositor ? 8 : 0,
                           GLX_DOUBLEBUFFER,  True,
                           None};
  int count = 0;
  GLXFBConfig* configs =
      glXChooseFBConfig(g_dpy, g_screen, fbAttribs, &count);
  if (configs != nullptr && count > 0) {
    // 有合成器时窗口必须是 depth=32 的 ARGB visual，否则 KWin 会把整窗
    // 当不透明处理（透明区显示黑块）。同时 FBConfig 要带 8 位 alpha。
    int best = -1;
    for (int i = 0; i < count; ++i) {
      XVisualInfo* vi = glXGetVisualFromFBConfig(g_dpy, configs[i]);
      if (vi == nullptr) continue;
      const bool depthOk = !g_hasCompositor || vi->depth == 32;
      int alpha = 0;
      glXGetFBConfigAttrib(g_dpy, configs[i], GLX_ALPHA_SIZE, &alpha);
      XFree(vi);
      if (depthOk && alpha >= 8) {
        best = i;
        break;
      }
    }
    if (best >= 0) {
      g_fbConfig = configs[best];
      g_visual = glXGetVisualFromFBConfig(g_dpy, g_fbConfig);
      g_visualOwned = true;  // glXGetVisualFromFBConfig 返回 X 分配的内存
    }
  }
  if (configs != nullptr) XFree(configs);
  if (g_visual == nullptr && g_hasCompositor) {
    // 回退：FBConfig 没找到 depth=32+alpha 的组合时，仍用 32 位 ARGB visual
    // 建窗口（context 走旧式 glXCreateContext），至少不会因找不到而黑屏。
    static XVisualInfo fallback{};
    if (XMatchVisualInfo(g_dpy, g_screen, 32, TrueColor, &fallback)) {
      g_visual = &fallback;
      g_visualOwned = false;
      g_fbConfig = nullptr;
    }
  }
  if (g_visual == nullptr) {
    Log("no usable GLX visual (need depth=32 + alpha=8 with compositor)");
    return false;
  }
  g_cmap = XCreateColormap(g_dpy, g_root, g_visual->visual, AllocNone);
  int alphaBits = 0;
  if (g_fbConfig != nullptr) {
    glXGetFBConfigAttrib(g_dpy, g_fbConfig, GLX_ALPHA_SIZE, &alphaBits);
  }
  Log("visual depth={} fbconfig alpha bits={}", g_visual->depth, alphaBits);
  return true;
}



void Render(Pet& pet) {
  glXMakeCurrent(g_dpy, pet.win, pet.ctx);
  // 视口按内容补偿量平移：窗口被 WM 挡在工作区内时，身体仍能贴到屏幕边缘。
  // GL 视口允许超出 drawable，超出的部分会被裁剪。
  glViewport(pet.drawOffX, -pet.drawOffY, pet.windowW, pet.windowH);
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glUseProgram(g_prog);
  glUniform1f(glGetUniformLocation(g_prog, "uScaleY"), pet.scaleY);
  glUniform1f(glGetUniformLocation(g_prog, "uFlip"), pet.flip ? 1.0f : 0.0f);
  glUniform1f(glGetUniformLocation(g_prog, "uDebugMask"),
              g_debug ? 1.0f : 0.0f);
  glUniform1i(glGetUniformLocation(g_prog, "uTex"), 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, linuxclips::TextureOf(pet.clip));
  glEnableVertexAttribArray(0);
  const GLfloat verts[8] = {-1.0f, -1.0f, 1.0f, -1.0f,
                            -1.0f, 1.0f,  1.0f, 1.0f};
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(0);
  // 调试时自检一次渲染结果（GL 内容在 GPU，XGetImage 读不到，只能 glReadPixels）。
  static bool probed = false;
  if (g_debug && !probed) {
    probed = true;
    const size_t pixels = static_cast<size_t>(pet.windowW) * pet.windowH;
    std::vector<unsigned char> buf(pixels * 4);
    glReadPixels(0, 0, pet.windowW, pet.windowH, GL_RGBA, GL_UNSIGNED_BYTE,
                 buf.data());
    size_t opaque = 0;
    size_t colored = 0;
    for (size_t i = 0; i < pixels; ++i) {
      if (buf[i * 4 + 3] <= 8) continue;
      ++opaque;
      if ((buf[i * 4] | buf[i * 4 + 1] | buf[i * 4 + 2]) != 0) ++colored;
    }
    Log("readback opaque={}/{} colored={} center={},{},{},{} (gl err {})",
        opaque, pixels, colored,
        buf[(pet.windowH / 2 * pet.windowW + pet.windowW / 2) * 4 + 0],
        buf[(pet.windowH / 2 * pet.windowW + pet.windowW / 2) * 4 + 1],
        buf[(pet.windowH / 2 * pet.windowW + pet.windowW / 2) * 4 + 2],
        buf[(pet.windowH / 2 * pet.windowW + pet.windowW / 2) * 4 + 3],
        glGetError());
  }
  glXSwapBuffers(g_dpy, pet.win);
  XFlush(g_dpy);
}

}  // namespace linuxrender
