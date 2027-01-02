"""Exercise the kernel query policy with synthetic process metadata."""
from pathlib import Path
import subprocess
import tempfile
import unittest


STUB = r"""
#include <string.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef struct {const char *id,*path; int uid,platform;} process;
typedef process *proc_t;
typedef int boolean_t;
#define FALSE 0
#define TRUE 1
enum { CS_OPS_STATUS,CS_OPS_IDENTITY,CS_OPS_ENTITLEMENTS_BLOB,CS_OPS_DER_ENTITLEMENTS_BLOB };
#define csproc_get_identity(p) ((p)->id)
#define csproc_get_platform_binary(p) ((p)->platform)
#define proc_best_name(p) ((p)->id)
#define marble_poster_provider(p) 0
#define marble_same_user(a,b) ((a)->uid==(b)->uid)
#define marble_matches_executable(a,b) (!strcmp((a)->path,(b)))
"""

CHECKS = r"""
static void check_pair(process a, process b) {
    assert(native_marble_poster_signature_query(&a, &b, CS_OPS_STATUS));
    assert(native_marble_poster_signature_query(&a, &b, CS_OPS_ENTITLEMENTS_BLOB));
    assert(native_marble_poster_signature_query(&a, &b, CS_OPS_DER_ENTITLEMENTS_BLOB));
    assert(!native_marble_poster_signature_query(&b, &a, CS_OPS_STATUS));
    assert(!native_marble_poster_signature_query(&a, &b, CS_OPS_IDENTITY));
    assert(!native_marble_poster_signature_query(&a, &b, 99));
    for (int i = 0; i < 2; ++i) {
        process *p = i ? &a : &b;
        process old = *p;
        p->uid = 502;
        assert(!native_marble_poster_signature_query(&a, &b, CS_OPS_STATUS));
        *p = old;
        p->platform = 0;
        assert(!native_marble_poster_signature_query(&a, &b, CS_OPS_STATUS));
        *p = old;
        p->path = "/tmp/app";
        assert(!native_marble_poster_signature_query(&a, &b, CS_OPS_STATUS));
        *p = old;
        p->id = "other";
        assert(!native_marble_poster_signature_query(&a, &b, CS_OPS_STATUS));
        *p = old;
    }
}
int main(void) {
    process followup = {"com.apple.AppleAccountUI.AAUIFollowUpExtension",
        "/System/Library/PrivateFrameworks/AppleAccountUI.framework/"
        "PlugIns/AAUIFollowUpExtension.appex/AAUIFollowUpExtension", 501, 1};
    process preferences = {"com.apple.Preferences", "/Applications/Preferences.app/Preferences", 501, 1};
    process angel = {"com.apple.ServicesPaymentAngel",
        "/Applications/ServicesPaymentAngel.app/ServicesPaymentAngel", 501, 1};
    process store = {"com.apple.appstored",
        "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored", 501, 1};
    check_pair(followup, preferences);
    check_pair(angel, store);
    assert(!native_marble_poster_signature_query(&followup, &store, CS_OPS_STATUS));
    assert(!native_marble_poster_signature_query(&angel, &preferences, CS_OPS_STATUS));
    assert(marble_followup_signature_queries == 3 && marble_payment_signature_queries == 3);
    assert(marble_poster_signature_queries == 0);
}
"""


class SignatureQueryTests(unittest.TestCase):
    def test_signature_queries(self):
        source = Path(__file__).resolve().parents[1] / "package/runtime/MarbleExecutableDirectory27.c"
        code = source.read_text()
        policy = code[code.index("static boolean_t marble_followup_host_query"):]
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "policy"
            subprocess.run(["clang", "-x", "c", "-", "-o", binary], check=True,
                           input=STUB + policy + CHECKS, text=True)
            subprocess.run([binary], check=True)
