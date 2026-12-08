# deko3d 0.5.0 with bug fixes, see README.md

file(GLOB DEKO3D_SOURCES CONFIGURE_DEPENDS source/*.cpp source/maxwell/*.cpp)
add_library(deko3d STATIC ${DEKO3D_SOURCES})
target_include_directories(deko3d PUBLIC include PRIVATE source generated)
target_compile_definitions(deko3d PUBLIC DK_HPP_SUPPORT_VECTOR PRIVATE __DK_INTERNAL__)
set_target_properties(deko3d PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS ON)
target_compile_options(deko3d PRIVATE -fno-rtti -fno-exceptions)
