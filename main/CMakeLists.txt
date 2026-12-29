idf_component_register(SRCS "main.c" "pn532.c" "crypto1.c" "led.c" "emulator.c" "miller.c" "mfc_tag.c"
                       INCLUDE_DIRS "."
                       REQUIRES driver esp_hw_support nvs_flash)
# Hot paths of the tag emulator run inside the reply window: optimise them.
set_source_files_properties(emulator.c mfc_tag.c crypto1.c miller.c PROPERTIES COMPILE_OPTIONS "-O2")
