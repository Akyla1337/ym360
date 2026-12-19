// Host-side smoke test for the Device Flow parsing: runs against the real oauth.yandex.ru, harmless (it only asks
// for a device code and polls once, which answers authorization_pending). Build notes in tests_host/README.
#include <stdio.h>
#include <string.h>

#include "ym_api.h"
#include "ym_http.h"

int main(void)
{
	if (ym_http_global_init() != 0) {
		printf("FAIL: curl init\n");
		return 1;
	}
	ym_http_set_ca("/etc/ssl/certs/ca-certificates.crt");

	YmDeviceCode code;
	memset(&code, 0, sizeof code);
	char err[256] = { 0 };
	const int rc = ym_auth_request_code(&code, err, sizeof err);
	printf("request_code rc=%d err='%s'\n", rc, err);
	printf("  device_code=%.40s...\n", code.device_code);
	printf("  user_code=%s\n", code.user_code);
	printf("  verification_url=%s\n", code.verification_url);
	printf("  expires_in=%d interval=%d\n", code.expires_in, code.interval);
	if (rc != 0 || !code.user_code[0] || !code.verification_url[0]) {
		printf("FAIL: device/code parsing\n");
		ym_http_global_cleanup();
		return 1;
	}

	char token[512] = { 0 };
	err[0] = '\0';
	const int rc2 = ym_auth_poll(code.device_code, token, sizeof token, err, sizeof err);
	printf("poll rc=%d (0=pending, expected) err='%s'\n", rc2, err);
	if (rc2 != 0) {
		printf("FAIL: poll should answer pending for a fresh code\n");
		ym_http_global_cleanup();
		return 1;
	}

	printf("PASS: device flow request and pending poll\n");
	ym_http_global_cleanup();
	return 0;
}
