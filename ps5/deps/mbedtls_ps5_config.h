/* mbedTLS user config for the console build (MBEDTLS_USER_CONFIG_FILE, applied over the default config).
 * The console has no /dev/urandom or getrandom; entropy comes from mbedtls_hardware_poll, which the title defines
 * (ps5/src/https_ps5.c, from the kernel's arc4random). */
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
