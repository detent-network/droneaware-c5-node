idf_component_register(SRCS "main.c" "api.c" "setup.c" "capture.c" "uplink.c" "link.c" "led.c" "board.c" "fwupdate.c"
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "portal.html" "agreement.txt"
                       REQUIRES esp-tls esp_wifi esp_event esp_netif nvs_flash esp_timer
                                esp_http_client esp_http_server mbedtls lwip spi_flash
                                esp_driver_uart esp_driver_usb_serial_jtag
                                esp_driver_gpio esp_driver_tsens esp_driver_rmt esp_ringbuf bt dns_server
                                app_update bootloader_support esp_app_format)
