/* The only file that sees the generated header. Keeping the values away from code that uses them
 * stops compiler diagnostics from showing their length or content. */
#include "secrets.h"
#include "tailnet_secrets.h"

const char secret_wifi_ssid[] = SECRET_WIFI_SSID;
const char secret_wifi_password[] = SECRET_WIFI_PASSWORD;
const char secret_ts_authkey[] = SECRET_TS_AUTHKEY;
