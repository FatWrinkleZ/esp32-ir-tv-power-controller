# IDF 5.3+ split the old "driver" component into esp_driver_* components.
if(IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR LESS 3)
    set(swtv_requires driver)
else()
    set(swtv_requires esp_driver_rmt esp_driver_uart esp_driver_gpio)
endif()

idf_component_register(SRCS "main.c" "ir_samsung.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES ${swtv_requires})
