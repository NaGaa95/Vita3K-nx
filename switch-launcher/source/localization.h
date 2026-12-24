#pragma once

#include <string_view>

// The renderer of the console's native graphics library
#ifdef __SWITCH2__
#define DEKO3D_NAME "Drako3D"
#else
#define DEKO3D_NAME "Deko3D"
#endif

namespace LauncherLocalization
{
void SetLanguage(std::string_view preference);
std::string_view Translate(std::string_view source);
std::string_view CurrentLanguage();
}
