// Only the video host loads the optional backend. No current-directory or PATH lookup.
#include <windows.h>
#include <cstdint>
#include <cwchar>
namespace {
HMODULE load_decoder() noexcept {
    wchar_t path[32768];
    auto n = GetModuleFileNameW(nullptr, path, 32768);
    if (!n || n >= 32768) return nullptr;
    auto leaf = std::wcsrchr(path, L'\\');
    if (!leaf || wcscpy_s(leaf+1,32768-(leaf+1-path),L"video\\arke_ffmpeg.dll")) return nullptr;
    return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}
FARPROC lookup(const char* name) noexcept {
    static const auto lib = load_decoder();
    return lib ? GetProcAddress(lib, name) : nullptr;
}
template<class T> T resolve(const char* name) noexcept {
    return reinterpret_cast<T>(reinterpret_cast<void*>(lookup(name)));
}
}
extern "C" {
int32_t arke_ff_open(const wchar_t* p, void** h, uint32_t* w, uint32_t* y, double* d, int32_t* a) {
    static auto f=resolve<decltype(&arke_ff_open)>("arke_ff_open");
    return f ? f(p,h,w,y,d,a) : HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
}
void arke_ff_close(void* h) {
    static auto f=resolve<decltype(&arke_ff_close)>("arke_ff_close");
    if (f) f(h);
}
int32_t arke_ff_control(void* h,int32_t op,double v) {
    static auto f=resolve<decltype(&arke_ff_control)>("arke_ff_control");
    return f ? f(h,op,v) : E_FAIL;
}
double arke_ff_position(void* h) {
    static auto f=resolve<decltype(&arke_ff_position)>("arke_ff_position");
    return f ? f(h) : 0.;
}
int32_t arke_ff_state(void* h) {
    static auto f=resolve<decltype(&arke_ff_state)>("arke_ff_state");
    return f ? f(h) : E_FAIL;
}
int32_t arke_ff_frame(void* h,uint8_t* pix,uint32_t w,uint32_t y) {
    static auto f=resolve<decltype(&arke_ff_frame)>("arke_ff_frame");
    return f ? f(h,pix,w,y) : E_FAIL;
}
}
