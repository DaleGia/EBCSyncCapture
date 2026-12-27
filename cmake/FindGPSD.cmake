find_path(GPSD_INCLUDE_DIR NAMES gps.h)
find_library(GPSD_LIBRARY NAMES gps)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(GPSD
    REQUIRED_VARS GPSD_LIBRARY GPSD_INCLUDE_DIR)

if(GPSD_FOUND AND NOT TARGET GPSD::GPSD)
    add_library(GPSD::GPSD UNKNOWN IMPORTED)
    set_target_properties(GPSD::GPSD PROPERTIES
        IMPORTED_LOCATION "${GPSD_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${GPSD_INCLUDE_DIR}")
endif()

mark_as_advanced(GPSD_INCLUDE_DIR GPSD_LIBRARY)
