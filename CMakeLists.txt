cmake_minimum_required(VERSION 3.20)
project(fconf LANGUAGES CXX)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND NOT DEFINED CMAKE_CXX_STANDARD
   AND "cxx_std_26" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    set(CMAKE_CXX_STANDARD 26)
endif()

add_library(fconf STATIC src/core.cpp src/ini.cpp src/json.cpp src/toml.cpp)
add_library(fconf::fconf ALIAS fconf)
target_include_directories(fconf PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_compile_features(fconf PUBLIC cxx_std_23)
set_target_properties(fconf PROPERTIES CXX_EXTENSIONS OFF UNITY_BUILD OFF)
if(MSVC)
    target_compile_options(fconf PRIVATE /bigobj /utf-8 /EHsc)
endif()

option(FCONF_BUILD_TESTS "Build fconf tests" OFF)
if(FCONF_BUILD_TESTS)
    enable_testing()
    foreach(name IN ITEMS parsers mapping)
        add_executable(fconf_${name} tests/${name}.cpp)
        target_link_libraries(fconf_${name} PRIVATE fconf::fconf)
        add_test(NAME fconf_${name} COMMAND fconf_${name})
    endforeach()
endif()

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(GNUInstallDirs)
    install(TARGETS fconf EXPORT fconfTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
    install(DIRECTORY include/ DESTINATION include)
    install(FILES third_party/tomlplusplus.LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/fconf")
    install(EXPORT fconfTargets FILE fconf-config.cmake NAMESPACE fconf::
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/fconf")
endif()
