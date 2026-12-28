// 没有窗口的 iOS 入口。系统要求进程从 UIKit 启动，这里不创建窗口，
// 启动后跑语言里的 main，结束就退出。
#include "runtime_cabi.h"

#include <cstdlib>

#import <UIKit/UIKit.h>

#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__APPLE__)
extern "C" void cm_async_defaults_link(void);
#endif

static int runLanguageMain() { return cm_call_language_entry(&cm_main); }

@interface CminusDelegate : NSObject <UIApplicationDelegate>
@end

@implementation CminusDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    (void)application;
    (void)launchOptions;
#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__APPLE__)
    cm_async_defaults_link();
#endif
    // 打包出的 app 没有地方再设环境变量。入口自己打开，运行的人不用关心这个开关。
    setenv("CMINUS_MAIN_EXCLUSIVE", "1", 1);
    exit(cm_rt_run(runLanguageMain));
}

@end

int main(int argc, char** argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([CminusDelegate class]));
    }
}
