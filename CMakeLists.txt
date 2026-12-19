# SPDX-License-Identifier: MIT
zephyr_include_directories(include)
if(CONFIG_PAW3395)
  zephyr_library()
  zephyr_library_sources(src/paw3395.c)
endif()
