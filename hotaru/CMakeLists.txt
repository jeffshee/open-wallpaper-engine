# hotaru's scene producer subprocess: offscreen owe-renderer -> dmabuf
# frames over a unix socket. See hotaru-owe-producer.cpp for the protocol.
add_executable(hotaru-owe-producer hotaru-owe-producer.cpp)
target_link_libraries(hotaru-owe-producer PRIVATE owe-renderer)
set_target_properties(hotaru-owe-producer PROPERTIES CXX_SCAN_FOR_MODULES ON)
install(TARGETS hotaru-owe-producer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
