add_library(
    codec
    STATIC
    include/codec/state.h
    include/codec/types.h
    src/atrac9.cpp
    src/atrac9_fast.cpp
    src/atrac9_fast.h
    src/decoder.cpp
    src/aac.cpp
    src/h264.cpp
    src/hardware_video.cpp
    src/mjpeg.cpp
    src/mp3.cpp
    src/pcm.cpp
    src/player.cpp
)

target_include_directories(codec PUBLIC include)
target_link_libraries(codec PRIVATE ffmpeg libatrac9 util) 
