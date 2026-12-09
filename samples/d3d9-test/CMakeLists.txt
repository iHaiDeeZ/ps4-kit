# d3d9-test: sample client of the kit's D3D9-on-Vulkan layer (gpu/ps4_d3d9.h). Run in WSL:
#   source toolchain/env.sh && ps4_cmake -S samples/d3d9-test -B $PSB/build/d3d9-test -G Ninja && ninja -C $PSB/build/d3d9-test
cmake_minimum_required(VERSION 3.20)
project(d3d9_test C CXX ASM)

if(NOT DEFINED ENV{PS4_KIT})
    set(ENV{PS4_KIT} "$ENV{HOME}/ps4-kit")
endif()
include($ENV{PS4_KIT}/ps4-kit.cmake)

add_executable(d3d9_test main.cpp)
target_compile_features(d3d9_test PRIVATE cxx_std_20)
ps4_kit_link_d3d9(d3d9_test)   # the layer + RADV on GNM + the kit's presenter on VideoOut
ps4_kit_app(d3d9_test)

# A small app calls so little libc that wrapped symbols (statvfs/fstatvfs) stay imports and
# create-fself refuses the eboot ("missing module for symbol"). Pull their libc definitions.
target_link_options(d3d9_test PRIVATE --undefined=statvfs --undefined=fstatvfs)
target_link_libraries(d3d9_test PRIVATE -lScePad -lSceUserService)
