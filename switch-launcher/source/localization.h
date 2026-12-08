#pragma once

#include <string>
#include <string_view>
#include <vector>

// The renderer of the console's native graphics library
#ifdef __SWITCH2__
#define DEKO3D_NAME "Drako3D"
#else
#define DEKO3D_NAME "Deko3D"
#endif

namespace LauncherLocalization
{
struct Language
{
  const char* code;
  const char* name;
};

void SetLanguage(std::string preference);
std::string_view Translate(std::string_view source);
const std::string& Preference();
std::string_view CurrentLanguage();
std::string DisplayName();
const std::vector<Language>& Languages();
int FindLanguage(std::string_view code);
}
