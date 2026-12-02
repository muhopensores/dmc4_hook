# dxvk_features: dmc4_hook's DXVK-only graphics as a plugin DLL (plugins\dxvk_features.dll in the game folder)
add_library(dxvk_features SHARED
  dxvk_features.cpp
  vk_bridge.cpp
  motion.cpp
  motion.hpp
  vk_bridge.hpp
  dxvk_interop.h)
target_include_directories(dxvk_features PRIVATE
  ${CMAKE_SOURCE_DIR}/plugin_sdk/include
  ${CMAKE_SOURCE_DIR}/dependencies/Vulkan-Headers/include)
target_compile_features(dxvk_features PRIVATE cxx_std_20)
target_compile_definitions(dxvk_features PRIVATE VK_NO_PROTOTYPES WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(dxvk_features PRIVATE d3d9)
# bin/plugins for every configuration (the top level sets bin per configuration, which would otherwise win)
set_target_properties(dxvk_features PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/plugins
  RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin/plugins
  RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin/plugins
  RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/bin/plugins
  RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/bin/plugins)
