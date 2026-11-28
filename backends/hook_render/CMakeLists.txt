# vespera_hook_render: frame-loop attachment backends (IFrameLoopHost):
#   Dx11FrameHost   - IDXGISwapChain::Present inline hook
#   OpenGlFrameHost - opengl32!wglSwapBuffers / gdi32!SwapBuffers inline hook
#   GenericTickHost - inline hook on an exported / signature-located game-loop function
add_library(vespera_hook_render STATIC
    src/dx11_frame_host.cpp
    src/generic_tick_host.cpp
    src/opengl_frame_host.cpp
    include/vespera/hook/dx11_frame_host.hpp
    include/vespera/hook/generic_tick_host.hpp
    include/vespera/hook/opengl_frame_host.hpp)
add_library(vespera::hook_render ALIAS vespera_hook_render)

target_include_directories(vespera_hook_render PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(vespera_hook_render
    PUBLIC  vespera::core d3d11 dxgi
    PRIVATE vespera::compile_options)
set_target_properties(vespera_hook_render PROPERTIES FOLDER "vespera/backends")
