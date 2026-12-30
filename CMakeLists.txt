cmake_minimum_required(VERSION 3.16)
project(hotplug C)

# Default to a Release build (-O2 / -O3) if no build type is specified
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Enforce standard C and match your current gcc flags
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(Curses REQUIRED)
find_package(Threads REQUIRED)

add_executable(hotplug
    hotplug.c
    pdf_share.c
    pdf_share.h
)

target_include_directories(hotplug PRIVATE
    ${CURSES_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(hotplug PRIVATE
    ${CURSES_LIBRARIES}
    Threads::Threads
)

# Apply your existing strict warning flags and -O2 optimization
target_compile_options(hotplug PRIVATE
    -O2
    -Wall
    -Wextra
    -Werror
)

# Optional: standard install target (installs to /usr/local/bin or CMAKE_INSTALL_PREFIX)
include(GNUInstallDirs)
install(TARGETS hotplug RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
