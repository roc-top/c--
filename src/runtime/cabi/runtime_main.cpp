// runtime_main.cpp：可执行文件的入口，调用生成代码中的 cm_main
// 进程入口。单独成一个目标文件，放进 libcminus_rt.a 后只在链接生成的程序时被拉入。
#include "runtime_cabi.h"

int main(int, char**) {
    return cm_rt_run(cm_main);
}
