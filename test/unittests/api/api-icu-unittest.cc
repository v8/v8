// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifdef V8_INTL_SUPPORT

#include <stdlib.h>

#include "include/v8-function.h"
#include "include/v8-isolate.h"
#include "include/v8-local-handle.h"
#include "src/flags/flags.h"
#include "src/heap/heap-allocator.h"
#include "src/objects/objects-inl.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "unicode/locid.h"

class ApiIcuTest : public v8::TestWithContext {
 public:
  void CheckLocaleSpecificValues(const char* locale, const char* date,
                                 const char* number) {
    CHECK(NewString(locale)->StrictEquals(
        RunJS("Intl.NumberFormat().resolvedOptions().locale")));
    CHECK(NewString(date)->StrictEquals(
        RunJS("new Date('02/14/2020 13:45').toLocaleString()")));
    CHECK(NewString(number)->StrictEquals(
        RunJS("Number(10000.3).toLocaleString()")));
  }

  void SetIcuLocale(const char* locale_name) {
    UErrorCode error_code = U_ZERO_ERROR;
    icu::Locale locale(locale_name);
    icu::Locale::setDefault(locale, error_code);
    CHECK(U_SUCCESS(error_code));
  }

  void CheckLocaleCaseMapping(const char* locale_name, const char* expression) {
    SetIcuLocale(locale_name);
    isolate()->LocaleConfigurationChangeNotification();
    CHECK(RunJS(expression)->IsTrue());
  }
};

TEST_F(ApiIcuTest, LocaleConfigurationChangeNotification) {
  icu::Locale default_locale = icu::Locale::getDefault();

  SetIcuLocale("en_US");
  isolate()->LocaleConfigurationChangeNotification();
  CheckLocaleSpecificValues("en-US", "2/14/2020, 1:45:00 PM", "10,000.3");

  SetIcuLocale("ru_RU");
  isolate()->LocaleConfigurationChangeNotification();
  CheckLocaleSpecificValues("ru-RU", "14.02.2020, 13:45:00", "10 000,3");

  SetIcuLocale("zh_CN");
  isolate()->LocaleConfigurationChangeNotification();
  CheckLocaleSpecificValues("zh-CN", "2020/2/14 13:45:00", "10,000.3");

  UErrorCode error_code = U_ZERO_ERROR;
  icu::Locale::setDefault(default_locale, error_code);
  CHECK(U_SUCCESS(error_code));
}

TEST_F(ApiIcuTest, LocaleConfigurationChangeNotificationCaseMapping) {
  icu::Locale default_locale = icu::Locale::getDefault();

  CheckLocaleCaseMapping("en_US",
                         "'i'.toLocaleUpperCase() === 'I' && "
                         "'I'.toLocaleLowerCase() === 'i'");
  CheckLocaleCaseMapping("tr_TR",
                         "'I'.toLocaleLowerCase() === '\\u0131' && "
                         "'i'.toLocaleUpperCase() === '\\u0130'");
  CheckLocaleCaseMapping("az_AZ", "'i'.toLocaleUpperCase() === '\\u0130'");
  CheckLocaleCaseMapping(
      "el_GR",
      "'\\u03ac\\u03cc\\u03cd\\u03ce'.toLocaleUpperCase() === "
      "'\\u0391\\u039f\\u03ab\\u03a9'");
  CheckLocaleCaseMapping("lt_LT", "'i\\u0307'.toLocaleUpperCase() === 'I'");
  CheckLocaleCaseMapping("en_US", "'i'.toLocaleUpperCase() === 'I'");

  UErrorCode error_code = U_ZERO_ERROR;
  icu::Locale::setDefault(default_locale, error_code);
  CHECK(U_SUCCESS(error_code));
}

// Regression test: clearing the isolate's locale caches inside a GC prologue
// callback during Intl.Locale.prototype.baseName string allocation must not
// use-after-free a heap-allocated (> SSO) cached baseName string.
TEST_F(ApiIcuTest, LocaleBaseNameCacheClearedDuringGC) {
  constexpr const char* kLongBaseName =
      "en-Latn-US-1901-1994-1996-alalc97-baku1926";
  v8::Local<v8::String> expected = NewString(kLongBaseName);

  // Warm the locale and baseName caches and compile the getter before enabling
  // the GC callback so subsequent calls hit the baseName cache directly.
  v8::Local<v8::Value> getter_val = RunJS(
      "globalThis.longLocale = new Intl.Locale("
      "'en-Latn-US-1901-1994-1996-alalc97-baku1926');"
      "function getBaseName() { return globalThis.longLocale.baseName; }"
      "getBaseName();"
      "getBaseName");
  CHECK(getter_val->IsFunction());
  v8::Local<v8::Function> get_base_name = getter_val.As<v8::Function>();

  int gc_callback_count = 0;
  v8::Isolate::GCCallbackWithData callback =
      [](v8::Isolate* isolate, v8::GCType, v8::GCCallbackFlags, void* data) {
        ++*static_cast<int*>(data);
        isolate->LocaleConfigurationChangeNotification();
      };
  isolate()->AddGCPrologueCallback(callback, &gc_callback_count);

#ifdef V8_ENABLE_ALLOCATION_TIMEOUT
  {
    v8::internal::FlagScope<int> no_random_gc(
        &v8::internal::v8_flags.random_gc_interval, 0);
    v8::internal::HeapAllocator::SetAllocationGcInterval(1);
    i_isolate()->heap()->set_allocation_timeout(1);

    // Every string allocation inside JSLocale::BaseName triggers GC and clears
    // the cache; alternating misses refill it so hits exercise GC-during-hit.
    for (int i = 0; i < 6; ++i) {
      v8::HandleScope inner_scope(isolate());
      v8::Local<v8::Value> result =
          get_base_name->Call(context(), v8::Undefined(isolate()), 0, nullptr)
              .ToLocalChecked();
      CHECK(expected->StrictEquals(result));
    }

    i_isolate()->heap()->ResetAllocationTimeouts();
  }
  CHECK_GT(gc_callback_count, 0);
#endif  // V8_ENABLE_ALLOCATION_TIMEOUT

  // Also exercise young-generation GC during repeated baseName cache hits in
  // builds without allocation timeouts (e.g. release).
  int before_loop_gcs = gc_callback_count;
  for (int i = 0; i < 40000; ++i) {
    v8::HandleScope inner_scope(isolate());
    v8::Local<v8::Value> result =
        get_base_name->Call(context(), v8::Undefined(isolate()), 0, nullptr)
            .ToLocalChecked();
    CHECK(expected->StrictEquals(result));
    if (gc_callback_count > before_loop_gcs && i >= 100) break;
  }

  isolate()->RemoveGCPrologueCallback(callback, &gc_callback_count);
}

#endif  // V8_INTL_SUPPORT
