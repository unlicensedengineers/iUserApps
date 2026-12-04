# The Store's window (plans/store.md). The cards and rows are Settings'.
add_user_app_sources(store
    ${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../settings/src/widgets.cpp)
target_include_directories(store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../settings/src)
