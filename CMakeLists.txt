cmake_minimum_required(VERSION 3.16)
project(NightLights LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(GDAL REQUIRED)
find_package(Freetype REQUIRED)
find_package(Fontconfig REQUIRED)

add_executable(ntl_timelapse ntl_timelapse.cpp)
target_compile_features(ntl_timelapse PRIVATE cxx_std_17)
set_target_properties(ntl_timelapse PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(ntl_timelapse PRIVATE -Wall -Wextra)
target_link_libraries(ntl_timelapse PRIVATE GDAL::GDAL Freetype::Freetype Fontconfig::Fontconfig)
