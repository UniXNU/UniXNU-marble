// SPDX-License-Identifier: BSD-2-Clause-Patent
// N104OS CommCenter compatibility shim for marble (SM7475 / Mav23 modem).
// Keeps the entire OS and UI on N104 (iPhone12,1 / N104AP, 828x1792 @ 2x) while
// answering CommCenter's modem-identity MobileGestalt queries as D83AP/iPhone16,1
// so libTelephonyUtilDynamic selects the Qualcomm Mav23 stack instead of Intel ICE19.
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { const void *replacement; const void *replacee; } \
    _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee \
    };

extern CFTypeRef MGCopyAnswer(CFStringRef, CFDictionaryRef);
extern CFDictionaryRef MGCopyMultipleAnswers(CFArrayRef, CFDictionaryRef);

static bool isCommCenter(void)
{
    const char *prog = getprogname();
    return prog && strcmp(prog, "CommCenter") == 0;
}

static CFStringRef overrideForKey(CFStringRef key)
{
    if (!key || !isCommCenter()) return NULL;
    if (CFGetTypeID(key) != CFStringGetTypeID()) return NULL;
    if (CFEqual(key, CFSTR("HWModelStr"))) return CFSTR("D83AP");
    if (CFEqual(key, CFSTR("ProductType"))) return CFSTR("iPhone16,1");
    return NULL;
}

static CFTypeRef marbleMGCopyAnswer(CFStringRef key, CFDictionaryRef options)
{
    CFStringRef value = overrideForKey(key);
    if (value) return CFRetain(value);
    return MGCopyAnswer(key, options);
}

static CFDictionaryRef marbleMGCopyMultipleAnswers(CFArrayRef keys, CFDictionaryRef options)
{
    CFDictionaryRef result = MGCopyMultipleAnswers(keys, options);
    if (!keys || !result || !isCommCenter()) return result;
    CFStringRef hwKey = CFSTR("HWModelStr");
    CFStringRef ptKey = CFSTR("ProductType");
    bool hasHw = CFDictionaryContainsKey(result, hwKey);
    bool hasPt = CFDictionaryContainsKey(result, ptKey);
    if (!hasHw && !hasPt) return result;
    CFMutableDictionaryRef mutable = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, result);
    if (!mutable) return result;
    if (hasHw) CFDictionarySetValue(mutable, hwKey, CFSTR("D83AP"));
    if (hasPt) CFDictionarySetValue(mutable, ptKey, CFSTR("iPhone16,1"));
    CFRelease(result);
    return mutable;
}

static void *marbleDlsym(void *handle, const char *symbol)
{
    if (symbol && isCommCenter()) {
        if (strcmp(symbol, "MGCopyAnswer") == 0) return (void *)&marbleMGCopyAnswer;
        if (strcmp(symbol, "MGCopyMultipleAnswers") == 0) return (void *)&marbleMGCopyMultipleAnswers;
    }
    return dlsym(handle, symbol);
}

DYLD_INTERPOSE(marbleDlsym, dlsym)
DYLD_INTERPOSE(marbleMGCopyAnswer, MGCopyAnswer)
DYLD_INTERPOSE(marbleMGCopyMultipleAnswers, MGCopyMultipleAnswers)
