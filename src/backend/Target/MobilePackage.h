// MobilePackage.h：由编译器按 --type=app 生成 Android APK 与 iOS IPA。
#ifndef backend_MobilePackage_h
#define backend_MobilePackage_h

#include "../Driver.h"

#include <functional>

namespace backend {

// 编译中间产物（Android 可执行文件或 iOS .app）。options 已填好目标、输出和 bundleApp。
using MobileCompileFn = std::function<int(Options)>;

// 按 options.packageApk / packageIosApp 编译并打包。成功返回 0。
int packageMobile(const Options& options, const MobileCompileFn& compile);

} // namespace backend

#endif
