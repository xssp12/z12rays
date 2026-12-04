cmake_minimum_required(VERSION 3.25)
project(z12rays LANGUAGES CXX)

# Ray tracing for BeamNG.drive (Vulkan renderer; Linux, and Windows built with mingw-w64: cmake/mingw-w64.cmake): an
# implicit Vulkan layer that runs inside the game, plus the ray-tracing module it loads at run time. The ray-tracing
# kernels themselves are built separately from the player's own game files (see shaders/kernels and tools/build-kernels.py).

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
set(WARNINGS -Wall -Wextra -Wno-missing-field-initializers)
# both libraries run inside the game's process: the C++ runtime is linked in (and hidden), so they need no newer libstdc++
# than the player's system has, and they do not clash with the one the game loads
if(WIN32)   # (Windows: every runtime library linked in, so the DLLs need only Windows' own)
  set(Z12RAYS_LINK -static -static-libstdc++ -static-libgcc -Wl,--no-undefined)
else()
  set(Z12RAYS_LINK -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,--no-undefined)
endif()

find_program(GLSLANG glslangValidator REQUIRED)
set(SHADER_DIR ${CMAKE_SOURCE_DIR}/shaders)
set(SPV_DIR ${CMAKE_BINARY_DIR}/spv)
file(MAKE_DIRECTORY ${SPV_DIR})

# --- the layer
add_library(VkLayer_Z12RAYS SHARED
  src/layer.cpp
  src/rtcore.cpp
  src/gfxcopy.cpp
  src/capture.cpp
  src/config.cpp
  src/glibc_compat.cpp)
target_include_directories(VkLayer_Z12RAYS PRIVATE ${CMAKE_SOURCE_DIR}/third_party/vulkan/include ${CMAKE_SOURCE_DIR}/src)
target_compile_options(VkLayer_Z12RAYS PRIVATE ${WARNINGS} -fvisibility=hidden)
target_link_options(VkLayer_Z12RAYS PRIVATE ${Z12RAYS_LINK})
if(WIN32)
  # VkLayer_Z12RAYS.dll (no "lib" prefix) and its loader manifest beside it: the installer registers the manifest's path under
  # HKCU\Software\Khronos\Vulkan\ImplicitLayers
  set_target_properties(VkLayer_Z12RAYS PROPERTIES PREFIX "")
  target_link_libraries(VkLayer_Z12RAYS PRIVATE shell32)
  set(LIBRARY_PATH ".\\\\VkLayer_Z12RAYS.dll")
  configure_file(${CMAKE_SOURCE_DIR}/dist/VkLayer_Z12RAYS.json.in ${CMAKE_BINARY_DIR}/VkLayer_Z12RAYS.json @ONLY)
else()
  target_link_libraries(VkLayer_Z12RAYS PRIVATE pthread dl)
endif()

# --- the ray-tracing module (libz12rays-rt.so): loaded by the layer (rt_module=1), reloaded when the file changes. Its GLSL
# compute shaders (scene decode, culling, sorting, the offline trace) are embedded
set(RT_EMBED "")
set(RT_SPV_FILES "")
foreach(name decode trace cull sort)
  set(out ${SPV_DIR}/rt_${name}.spv)
  add_custom_command(OUTPUT ${out}
    COMMAND ${GLSLANG} -V --target-env vulkan1.3 ${SHADER_DIR}/z12rays_rt_${name}.comp -o ${out} --quiet
    DEPENDS ${SHADER_DIR}/z12rays_rt_${name}.comp COMMENT "glslang rt_${name}" VERBATIM)
  list(APPEND RT_SPV_FILES ${out})
  list(APPEND RT_EMBED "rt_${name}=${out}")
endforeach()
set(RT_SHADER_HEADER ${CMAKE_BINARY_DIR}/generated/z12rays_rt_shaders.hpp)
string(REPLACE ";" "|" RT_EMBED_ARG "${RT_EMBED}")
add_custom_command(OUTPUT ${RT_SHADER_HEADER}
  COMMAND ${CMAKE_COMMAND} -DOUT=${RT_SHADER_HEADER} "-DFILES=${RT_EMBED_ARG}" -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  DEPENDS ${RT_SPV_FILES} ${CMAKE_SOURCE_DIR}/cmake/embed.cmake COMMENT "embedding RT SPIR-V" VERBATIM)
set(RT_MODULE_SOURCES
  modules/rt/rt_internal.hpp
  modules/rt/module.cpp modules/rt/gpu.cpp modules/rt/spirv.cpp modules/rt/jobs.cpp modules/rt/passes.cpp
  modules/rt/cubemap.cpp modules/rt/cull.cpp modules/rt/static_scene.cpp modules/rt/road_layer.cpp modules/rt/dynamic_scene.cpp
  modules/rt/calibration.cpp modules/rt/frame.cpp modules/rt/lifetime.cpp
  modules/rt/offline_capture.cpp   # (the old rt_capture=N debug capture)
  src/glibc_compat.cpp)
add_library(z12rays-rt SHARED ${RT_MODULE_SOURCES} ${RT_SHADER_HEADER})
target_include_directories(z12rays-rt PRIVATE ${CMAKE_SOURCE_DIR}/third_party/vulkan/include ${CMAKE_BINARY_DIR}/generated ${CMAKE_SOURCE_DIR}/src)
target_compile_options(z12rays-rt PRIVATE ${WARNINGS} -fvisibility=hidden)
target_link_options(z12rays-rt PRIVATE ${Z12RAYS_LINK})
if(WIN32)
  set_target_properties(z12rays-rt PROPERTIES PREFIX "")   # z12rays-rt.dll, found by the layer beside itself
endif()

# --- z12rays-dxc: dxc's command line run by the game's own compiler (BinLinux/libdxcompiler.so, Bin64\dxcompiler.dll): the
# installers compile the kernels with it, nothing downloaded. Its C++ runtime linked in, as the libraries'
add_executable(z12rays-dxc tools/z12rays-dxc.cpp src/glibc_compat.cpp)   # (the stand-ins: no newer glibc than the game's)
target_compile_options(z12rays-dxc PRIVATE ${WARNINGS})
if(WIN32)
  target_link_options(z12rays-dxc PRIVATE -static -static-libstdc++ -static-libgcc)
  target_link_libraries(z12rays-dxc PRIVATE shell32)
else()
  target_link_options(z12rays-dxc PRIVATE -static-libstdc++ -static-libgcc)
  target_link_libraries(z12rays-dxc PRIVATE dl)
endif()

# --- development tools and tests (-DZ12RAYS_DEV=ON): spvcheck needs the Vulkan loader's development library (libvulkan.so)
option(Z12RAYS_DEV "build spvcheck and the tests" OFF)
if(Z12RAYS_DEV)
# spvcheck: creates the compute pipelines on any Vulkan driver (e.g. Mesa lavapipe: VK_ICD_FILENAMES=.../lvp_icd.json)
add_executable(spvcheck tools/spvcheck.cpp)
target_include_directories(spvcheck PRIVATE third_party/vulkan/include)
target_compile_options(spvcheck PRIVATE ${WARNINGS})
target_link_libraries(spvcheck PRIVATE vulkan)

# --- tests (ctest): the pipeline create-info copy and the config parser
enable_testing()
foreach(t gfxcopy config)
  add_executable(test_${t} tests/test_${t}.cpp src/${t}.cpp)
  target_include_directories(test_${t} PRIVATE ${CMAKE_SOURCE_DIR}/third_party/vulkan/include ${CMAKE_SOURCE_DIR}/src)
  target_compile_options(test_${t} PRIVATE ${WARNINGS})
  add_test(NAME ${t} COMMAND test_${t})
endforeach()
endif()
