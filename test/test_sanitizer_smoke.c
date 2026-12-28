/*
 * test_sanitizer_smoke.c - Sanitizer 构建冒烟测试（TSan/ASan）
 *
 * 仅在 NETLEAF_ENABLE_TSAN / NETLEAF_ENABLE_ASAN 构建下由 ctest 注册。
 * 使用原子计数确保无真实数据竞争：若 sanitizer 运行时正常则通过；
 * 若运行环境不支持（如 Android proot 报 TSan 内存映射错误），ctest 按 SKIP_RETURN_CODE /
 * SKIP_REGULAR_EXPRESSION 记为跳过。
 */
#include <stdio.h>
#include <pthread.h>

static int g_val = 0;

static void* worker(void* arg) {
    (void)arg;
    for (int i = 0; i < 10000; i++)
        __atomic_add_fetch(&g_val, 1, __ATOMIC_RELAXED);
    return NULL;
}

int main(void) {
    pthread_t t1, t2;
    if (pthread_create(&t1, NULL, worker, NULL) != 0) return 1;
    if (pthread_create(&t2, NULL, worker, NULL) != 0) {
        pthread_join(t1, NULL);
        return 1;
    }
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    printf("SanitizerSmokeTest: g_val=%d\n", g_val);
    return g_val == 20000 ? 0 : 1;
}
