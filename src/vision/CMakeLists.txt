# The vision sidecar's shared parts (docs/19-vision-sidecar.md): the framing both ends speak, the
# daemon body b70-visiond runs, the client the text process holds with the spawn rules around the
# daemon, and the encoder interface with its deterministic stand-in. No kernels: nothing here touches
# the card but the handshake line.
add_library(b70_vision STATIC protocol.cc encoder.cc daemon.cc client.cc sidecar.cc)
target_include_directories(b70_vision PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(b70_vision PUBLIC b70_l0 b70_third_party_json)
