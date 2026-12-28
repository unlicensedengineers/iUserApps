# The desktop's apps as programs of Windows, Linux and macOS, on the UI
# library's host runtime (../outside/ilibcxx/host/README.md):
#
#   cmake -S host -B build-host -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
#   cmake --build build-host
#
# The programs are in build-host/bin, with the fonts and icons in System/.
cmake_minimum_required(VERSION 3.24)
project(zandex_host_apps LANGUAGES C CXX)

option(ZANDEX_HOST_TESTS "Build the runtime's test" ON)
if(ZANDEX_HOST_TESTS)
    enable_testing()
endif()
add_subdirectory(../outside/ilibcxx/host runtime)

# Apps that need no more of the system than the runtime has. Not here: those
# that are the system's (Settings, Files, Store, Task Manager, Terminal) and
# those that need its sound or its curl (Music, Clock, Weather, Mail).
foreach(app calculator calendar notepad notes photos tiles ui-demo)
    zandex_add_host_app(${app} ../${app}/src/main.cpp)
endforeach()
