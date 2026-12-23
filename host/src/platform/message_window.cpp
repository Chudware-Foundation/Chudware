#include "platform/message_window.h"

#include <glad/gl.h>
#include <GLFW/glfw3.h>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <algorithm>
#include <cmath>

namespace platform {

bool showMessageWindow(const char* title, const std::string& text) {
    GLFWwindow* app = glfwGetCurrentContext();
    // The same choice of X11 before Wayland as run_gui(). No effect when GLFW already runs.
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
    if (!glfwInit()) {
        glfwInitHint(GLFW_PLATFORM, GLFW_ANY_PLATFORM);
        if (!glfwInit()) return false;
    }
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHintString(GLFW_X11_CLASS_NAME, "chudware");
    glfwWindowHintString(GLFW_X11_INSTANCE_NAME, "chudware");
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "chudware");
    GLFWwindow* win = glfwCreateWindow(480, 240, title, nullptr, nullptr);
    if (!win) return false;
    glfwMakeContextCurrent(win);
    if (!gladLoadGL((GLADloadfunc)glfwGetProcAddress)) return false;
    glfwSwapInterval(1);

    // X11 measures windows in pixels; Wayland scales them itself.
    float scale = 1.0f, unused = 1.0f;
    if (glfwGetPlatform() != GLFW_PLATFORM_WAYLAND) glfwGetWindowContentScale(win, &scale, &unused);
    scale = std::max(1.0f, scale);
    int width = 0, height = 0, pixels = 0;
    glfwGetWindowSize(win, &width, &height);
    glfwGetFramebufferSize(win, &pixels, nullptr);

    ImGui::SetCurrentContext(ImGui::CreateContext());
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImFontConfig font;
    font.SizePixels = 13.0f * std::round(scale);  // the built-in font is sharp at multiples of 13
    font.RasterizerDensity = width > 0 ? std::max(1.0f, float(pixels) / float(width)) : 1.0f;
    io.Fonts->AddFontDefault(&font);
    ImGui::StyleColorsLight();
    ImGui::GetStyle().WindowPadding = ImVec2(20, 18);
    ImGui::GetStyle().FramePadding = ImVec2(18, 6);
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui_ImplGlfw_InitForOpenGL(win, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    // Two frames measure the text; then the window gets that height and appears.
    for (int frame = 0; !glfwWindowShouldClose(win); ++frame) {
        if (frame > 2) glfwWaitEventsTimeout(0.5);
        else glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("message", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::Dummy(ImVec2(0, 8 * scale));
        if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
            glfwSetWindowShouldClose(win, GLFW_TRUE);
        const float bottom = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
        ImGui::End();
        ImGui::Render();
        int w = 0, h = 0;
        glfwGetFramebufferSize(win, &w, &h);
        glViewport(0, 0, w, h);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(win);
        if (frame == 0) glfwSetWindowSize(win, int(480 * scale), height);
        if (frame == 1) {
            const int w2 = int(480 * scale), h2 = int(std::ceil(bottom));
            glfwSetWindowSize(win, w2, h2);
            int x = 0, y = 0, areaW = 0, areaH = 0;
            if (GLFWmonitor* monitor = glfwGetPrimaryMonitor())
                glfwGetMonitorWorkarea(monitor, &x, &y, &areaW, &areaH);
            if (glfwGetPlatform() != GLFW_PLATFORM_WAYLAND && areaW > 0)
                glfwSetWindowPos(win, x + (areaW - w2) / 2, y + (areaH - h2) / 2);
            if (app) glfwHideWindow(app);
            glfwShowWindow(win);
        }
    }
    return true;
}

}  // namespace platform
