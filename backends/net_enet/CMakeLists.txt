# vespera_net_enet: ENet UDP transport backend.
add_library(vespera_net_enet STATIC
    src/enet_transport.cpp
    include/vespera/net/enet_transport.hpp)
add_library(vespera::net_enet ALIAS vespera_net_enet)

target_include_directories(vespera_net_enet PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
# enet carries ws2_32 + winmm as interface link dependencies (Dependencies.cmake).
target_link_libraries(vespera_net_enet
    PUBLIC  vespera::core
    PRIVATE enet vespera::compile_options)
set_target_properties(vespera_net_enet PROPERTIES FOLDER "vespera/backends")
