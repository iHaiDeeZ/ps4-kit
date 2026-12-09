# mic-test: which way of opening the PS4's microphone works, with a live level meter, loopback and a
# 5 s recording (see main.cpp). CPU-drawn screen, no GPU stack.
#   samples/mic-test/build.sh
cmake_minimum_required(VERSION 3.20)
project(mic_test C CXX ASM)
include(${CMAKE_CURRENT_LIST_DIR}/../../ps4-kit.cmake)

set(MIC_TEST_VERSION "00.00" CACHE STRING "Version shown on screen")

add_executable(mic_test main.cpp)
target_compile_features(mic_test PRIVATE cxx_std_20)
target_compile_definitions(mic_test PRIVATE MIC_TEST_VERSION="${MIC_TEST_VERSION}")
target_link_libraries(mic_test PRIVATE -lSceAudioIn -lSceAudioOut -lSceUserService -lScePad -lSceVideoOut -lSceSystemService)
ps4_kit_app(mic_test)
