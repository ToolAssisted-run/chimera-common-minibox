/* Guest with an initialized _Thread_local variable for check-wbx.sh's x86-64
 * Intel Mac TLS tests. */
#include <emulibc.h>
#include <stdint.h>

static _Thread_local uint64_t tls_val = 42;

ECL_EXPORT uint64_t ReadTls(uint64_t delta) {
	tls_val += delta;
	return tls_val;
}
