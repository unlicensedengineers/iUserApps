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

# The program (as its app.json's "launch" names it), its bundle, its folder
# here and its icon, as in the system's own CMakeLists.txt. Not here: the apps
# that manage the system (Settings, Store, Task Manager, Wallpapers).
foreach(app "calculator Calculator calculator calculator"
            "calendar Calendar calendar calendar"
            "clock Clock clock clock"
            "files Files file-browser folder"
            "mail Mail mail mail"
            "music Music music music"
            "notepad Notepad notepad file-text"
            "notes Notes notes notepad"
            "photos Photos photos image"
            "terminal Terminal terminal terminal"
            "tiles Tiles tiles tiles"
            "weather Weather weather cloud-sun")
    separate_arguments(app)
    list(GET app 0 name)
    list(GET app 1 bundle)
    list(GET app 2 folder)
    list(GET app 3 icon)
    zandex_add_host_app(${name} ../${folder}/src/main.cpp
        BUNDLE ${bundle} ${CMAKE_CURRENT_SOURCE_DIR}/../${folder}/app.json ${icon})
endforeach()
zandex_add_host_app(ui-demo ../ui-demo/src/main.cpp)
