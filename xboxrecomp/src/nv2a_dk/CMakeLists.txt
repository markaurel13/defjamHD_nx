# Bare-metal Deko3D renderer for the NV2A pushbuffer executor (Nintendo Switch).
# Reuses gl_vsh.c and gl_psh.c (with nv2a_shader_vk=1, set=0 stripped) and
# compiles GLSL -> DKSH using vendored patched uam (thirdparty/uam).

set(NV2A_GL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../nv2a_gl")

add_library(xbox_nv2a_dk STATIC
    nv2a_dk.c
    nv2a_dk_uam.cpp
    nv2a_hdtex.c
    lz4/lz4.c
    ${NV2A_GL_DIR}/gl_vsh.c
    ${NV2A_GL_DIR}/gl_psh.c
)

target_include_directories(xbox_nv2a_dk
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE
        ${NV2A_GL_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../../include
        ${CMAKE_CURRENT_SOURCE_DIR}/../nv2a
        ${CMAKE_CURRENT_SOURCE_DIR}/../kernel
        ${CMAKE_CURRENT_SOURCE_DIR}/lz4
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../thirdparty/uam
        "$ENV{DEVKITPRO}/portlibs/switch/include"
)

target_link_libraries(xbox_nv2a_dk
    PUBLIC
        xbox_nv2a
        deko3d
        uamlib
        png16
        z
        nx
)

target_compile_features(xbox_nv2a_dk PRIVATE cxx_std_17 c_std_11)
if(NOT MSVC)
    target_compile_options(xbox_nv2a_dk PRIVATE -O3)
endif()
