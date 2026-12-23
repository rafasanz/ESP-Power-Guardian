idf_component_register(
    SRCS
        "app_main.cpp"
        "guardian_state.cpp"
        "status_led.cpp"
        "nut_server.cpp"
        "settings.cpp"
        "wifi_manager.cpp"
        "web_server.cpp"
        "usb_monitor.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_timer nvs_flash lwip driver esp_http_server app_update usb
)
# Share PROJECT_VER with the web UI and NUT.
idf_build_get_property(epg_version PROJECT_VER)
target_compile_definitions(${COMPONENT_LIB} PRIVATE EPG_VERSION="${epg_version}")
