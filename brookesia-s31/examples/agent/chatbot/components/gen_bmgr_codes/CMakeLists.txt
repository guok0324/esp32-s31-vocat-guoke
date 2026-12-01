# Board information output
message(STATUS "Selected Board: esp32_s31_vocat")
message(STATUS "Board Path: ../../../../../hal/brookesia_hal_boards/boards/espressif/esp32_s31_vocat")

idf_component_register(
    SRC_DIRS "." "../../../../../hal/brookesia_hal_boards/boards/espressif/esp32_s31_vocat"
    INCLUDE_DIRS "." "../../../../../hal/brookesia_hal_boards/boards/espressif/esp32_s31_vocat"
    REQUIRES esp_board_manager
)

# This is equivalent to adding WHOLE_ARCHIVE option to the idf_component_register call above:
idf_component_set_property(${COMPONENT_NAME} WHOLE_ARCHIVE TRUE)
