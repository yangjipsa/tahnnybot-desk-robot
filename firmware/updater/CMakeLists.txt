# TahnnyBot updater: tiny app in the "factory" partition that receives the main app over Wi-Fi into ota_0.
# Build: ../idf.sh -C updater build  (uses ../partitions.csv; the bootloader comes from the main project)
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tahnny_updater)
