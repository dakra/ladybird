# The settings of a build of zweipunkt without the browser and Qt:
#
#     Meta/ladybird.py vcpkg --preset Distribution
#     cmake --preset Distribution -C UI/Zweipunkt/standalone.cmake
#     ninja -C Build/distribution zweipunkt
#
# ninja alone does not notice a changed vcpkg.json. CC and CXX have to name a compiler that can build Ladybird if the
# default one can't, and RUST_CARGO and RUST_RUSTC (with -D) the Rust of rustup if Homebrew has one too. On Linux on
# arm64, vcpkg needs VCPKG_FORCE_SYSTEM_BINARIES=1 in the environment.

set(ZWEIPUNKT_ONLY ON CACHE BOOL "" FORCE)
set(LADYBIRD_ENABLE_SPARKLE OFF CACHE BOOL "" FORCE)

# The manifest of Ladybird asks for Qt on every system but Linux.
file(READ "${CMAKE_SOURCE_DIR}/vcpkg.json" manifest)
string(JSON index LENGTH "${manifest}" dependencies)
while (index GREATER 0)
    math(EXPR index "${index} - 1")
    string(JSON name ERROR_VARIABLE not_an_object GET "${manifest}" dependencies ${index} name)
    if (name MATCHES "^qt")
        string(JSON manifest REMOVE "${manifest}" dependencies ${index})
    endif()
endwhile()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/vcpkg-manifest/vcpkg.json" CONTENT "${manifest}" @ONLY)
set(VCPKG_MANIFEST_DIR "${CMAKE_BINARY_DIR}/vcpkg-manifest" CACHE PATH "" FORCE)
set(VCPKG_OVERLAY_PORTS "${CMAKE_SOURCE_DIR}/Meta/CMake/vcpkg/overlay-ports" CACHE PATH "" FORCE)
