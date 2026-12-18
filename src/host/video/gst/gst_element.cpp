#include "host/video/gst/gst_element.hpp"

#include <mutex>
#include <string>
#include <unordered_map>

#include <gst/gst.h>

namespace archstreamer {
namespace {

std::once_flag g_gst_once;
bool g_gst_available = false;

void ensure_gst_initialized() {
    std::call_once(g_gst_once, [] {
        GError* error = nullptr;
        g_gst_available = gst_init_check(nullptr, nullptr, &error);
        if (error != nullptr) {
            g_error_free(error);
        }
    });
}

} // namespace

bool gst_factory_available(const char* element) {
    ensure_gst_initialized();
    if (!g_gst_available || element == nullptr || element[0] == '\0') {
        return false;
    }
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, bool> cache;
    std::lock_guard lock(cache_mutex);
    const std::string key{element};
    if (const auto found = cache.find(key); found != cache.end()) {
        return found->second;
    }
    GstElementFactory* factory = gst_element_factory_find(element);
    const bool available = factory != nullptr;
    if (factory != nullptr) {
        gst_object_unref(factory);
    }
    cache.emplace(key, available);
    return available;
}

bool gst_factory_has_property(const char* element, const char* property) {
    if (!gst_factory_available(element) || property == nullptr || property[0] == '\0') {
        return false;
    }
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, bool> cache;
    std::lock_guard lock(cache_mutex);
    const std::string key = std::string(element) + '\0' + property;
    if (const auto found = cache.find(key); found != cache.end()) {
        return found->second;
    }
    GstElement* instance = gst_element_factory_make(element, nullptr);
    bool has = false;
    if (instance != nullptr) {
        has = g_object_class_find_property(G_OBJECT_GET_CLASS(instance), property) != nullptr;
        gst_object_unref(instance);
    }
    cache.emplace(key, has);
    return has;
}

} // namespace archstreamer
