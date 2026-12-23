idf_component_register(SRCS "main.c" "secrets.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES microlink nvs_flash esp_wifi esp_netif esp_event esp_timer lwip)

# Wi-Fi name, password and auth key: secrets/tailnet.env -> build/secrets/tailnet_secrets.h
idf_build_get_property(python PYTHON)
get_filename_component(repo_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(secrets_env "${repo_root}/secrets/tailnet.env")
set(secrets_gen "${repo_root}/tools/gen_secrets.py")
set(secrets_h "${CMAKE_BINARY_DIR}/secrets/tailnet_secrets.h")
add_custom_command(OUTPUT "${secrets_h}"
                   COMMAND "${python}" "${secrets_gen}" --env "${secrets_env}" --out "${secrets_h}"
                   DEPENDS "${secrets_env}" "${secrets_gen}"
                   VERBATIM)
add_custom_target(m1_secrets DEPENDS "${secrets_h}")
add_dependencies(${COMPONENT_LIB} m1_secrets)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_BINARY_DIR}/secrets")
