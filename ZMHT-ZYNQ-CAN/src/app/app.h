/*
 * 应用入口：向main提供单一生命周期调用，其他状态仅在应用内部共享。
 * Application entry: expose one lifecycle call; keep shared state inside the app.
 */
#ifndef ZMHT_APP_API_H
#define ZMHT_APP_API_H

/*
 * 运行应用并返回原主函数结果；仅调用一次，阻塞至退出。
 * Run once until shutdown and return the original application exit result.
 */
int app_run(void);

#endif /* ZMHT_APP_API_H */
