idf_component_register(
    SRCS "espnow_remote.cpp"
    INCLUDE_DIRS "include"
    REQUIRES "esp_wifi" "tl_expected"
    PRIV_REQUIRES "esp_netif" "esp_event" "esp_timer" "nvs_flash")

target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_20)
