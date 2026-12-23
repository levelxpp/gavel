# Vendored copy of Kestrel (https://github.com/levelxpp/Kestrel), the author's own Kafka-style
# replicated log. Gavel uses it as the durable, replicated event log of its coordinators.
add_library(kestrel STATIC
  src/crc32.cpp src/protocol.cpp src/record_codec.cpp src/net.cpp src/segment.cpp src/partition.cpp
  src/log_manager.cpp src/offset_store.cpp src/server.cpp src/broker.cpp src/cluster.cpp src/client.cpp)
target_include_directories(kestrel PUBLIC include)
target_link_libraries(kestrel PUBLIC Threads::Threads)

add_executable(kestrel_broker tools/kestrel_broker.cpp)
target_link_libraries(kestrel_broker PRIVATE kestrel)
set_target_properties(kestrel_broker PROPERTIES OUTPUT_NAME kestrel-broker RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
