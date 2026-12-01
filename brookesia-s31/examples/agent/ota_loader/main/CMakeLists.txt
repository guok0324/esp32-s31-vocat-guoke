idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES app_update spi_flash fatfs sdmmc driver mbedtls
)
