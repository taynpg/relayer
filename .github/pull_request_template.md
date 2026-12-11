## 这个 PR 做了什么

<!-- 一两句话。细节留给代码和 commit message。 -->

## 为什么

<!-- 关联 issue：Closes #123 -->

## 自查清单

- [ ] `cmake --build` 在 `-DRELAYER_WERROR=ON` 下零告警通过
- [ ] `ctest --test-dir build --output-on-failure` 全过（protocol / integration）
- [ ] 新逻辑有对应测试；修 bug 的 PR 有能复现原问题的用例
- [ ] 涉及协议改动时，已同步更新 `src/core/messages.h` 与相关测试
- [ ] GUI 行为改动已在本地启动验证（布局 / 拖放 / 菜单）
- [ ] 已更新 `README.md` 中受影响的构建或用法说明

## 需要 reviewer 特别注意的地方

<!-- 例如：这里我绕开了一个路径规范化边界条件；
     这段传输状态机的时序我推了两遍仍不确定；
     自通信走本地直拷而不是网络回环，原因写在 file_service.cpp 注释里。 -->
