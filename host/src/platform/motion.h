#pragma once

// Desktop preference for decorative animation. Linux uses the same optional
// GIO support as the file portal. A missing desktop preference allows motion.
#if defined(__EMSCRIPTEN__)
#include <emscripten/em_asm.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__) && defined(CHUDWARE_WITH_FILE_PORTAL)
#include <gio/gio.h>
#endif

namespace platform {

inline bool prefersReducedMotion() {
#if defined(__EMSCRIPTEN__)
    return EM_ASM_INT({
        return typeof matchMedia === "function" && matchMedia("(prefers-reduced-motion: reduce)").matches ? 1 : 0;
    }) != 0;
#elif defined(_WIN32)
    BOOL animate = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0) && !animate;
#elif defined(__linux__) && defined(CHUDWARE_WITH_FILE_PORTAL)
    struct Desktop {
        GSettings* settings = nullptr;
        Desktop() {
            auto* source = g_settings_schema_source_get_default();
            if (!source) return;
            auto* schema = g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE);
            if (!schema) return;
            if (g_settings_schema_has_key(schema, "enable-animations"))
                settings = g_settings_new_full(schema, nullptr, nullptr);
            g_settings_schema_unref(schema);
        }
        ~Desktop() { if (settings) g_object_unref(settings); }
    };
    static Desktop desktop;
    return desktop.settings && !g_settings_get_boolean(desktop.settings, "enable-animations");
#else
    return false;
#endif
}

}  // namespace platform
