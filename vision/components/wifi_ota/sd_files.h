// SD card file browser at http://192.168.4.1/files/ (see sd_files.c). Private to wifi_ota.
#pragma once

#include "esp_http_server.h"

// Adds the /files handlers to the update server. The server must use httpd_uri_match_wildcard.
void sd_files_register(httpd_handle_t server);
