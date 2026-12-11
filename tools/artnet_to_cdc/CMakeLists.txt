# Art-Net → COM(CDC) 测试工具
# 监听 ArtDmx 数据报, 把完整原始包写入 CDC 串口

add_executable(artnet_to_cdc
    main.cpp
    ${CMAKE_SOURCE_DIR}/src/output/ArtNetCdcBridge.cpp
)

target_include_directories(artnet_to_cdc PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(artnet_to_cdc PRIVATE
    Qt5::Core
    Qt5::Network
    Qt5::SerialPort
)

if(WIN32)
    target_link_libraries(artnet_to_cdc PRIVATE ws2_32)
endif()
