cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "shell.c"
                    INCLUDE_DIRS "include"
                    REQUIRES console esp_common freertos)
