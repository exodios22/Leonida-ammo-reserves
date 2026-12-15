cmake_minimum_required(VERSION 3.20)
project(leonida_ammo_reserves CXX)

if(NOT WIN32)
    message(FATAL_ERROR "This plugin targets the Windows VISE runner.")
endif()

# Path to the VISE SDK headers (vise.hpp, vise_game.hpp, vise_natives.hpp).
# Defaults to a VISE checkout next to this repository.
set(VISE_SDK_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../VISE/sdk/include"
    CACHE PATH "VISE SDK include directory")
if(NOT EXISTS "${VISE_SDK_INCLUDE}/vise.hpp")
    message(FATAL_ERROR "vise.hpp not found in VISE_SDK_INCLUDE='${VISE_SDK_INCLUDE}'. "
                        "Pass -DVISE_SDK_INCLUDE=<VISE>/sdk/include")
endif()

add_library(ammo_capacity_asi SHARED src/main.cpp)
target_include_directories(ammo_capacity_asi PRIVATE "${VISE_SDK_INCLUDE}")
target_compile_features(ammo_capacity_asi PRIVATE cxx_std_20)
set_target_properties(ammo_capacity_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "ammo-capacity"
    SUFFIX ".asi"
    MSVC_RUNTIME_LIBRARY "MultiThreaded"
)
if(MSVC)
    target_compile_options(ammo_capacity_asi PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
