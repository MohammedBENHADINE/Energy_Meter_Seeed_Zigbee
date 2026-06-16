idf_component_register(SRCS "zb_meter.c" "metering.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES driver nvs_flash bl0939)
