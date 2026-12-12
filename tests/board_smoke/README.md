# AC101S 整机静音冒烟测试

此工具离线读取一份完整的串口日志。使用同一份固件连续运行 100 轮，首轮检查传感器与实际控件，第二轮检查返回抽屉和滚动位置，每轮依次打开 23 个应用和 17 个子页面。轮次结束后仍有息屏唤醒与整机专项，需等到最后的 SUMMARY。

在已匹配板卡 Flash 容量、分区、ESP-IDF 和本地配置的测试构建目录中启用以下选项。

```text
-DAETHER_UI_SELFTEST=ON
-DAETHER_UI_SELFTEST_ROUNDS=100
-DAETHER_UI_SELFTEST_SILENT=ON
-DAETHER_RADIO_SELFTEST=ON
```

测试期间保持供电与板子静止，屏幕朝上。测试会扫描附近的无线设备、在 TF 卡上操作自己的临时文件，并在壁纸分区空闲时验证壁纸写入及清理。静音模式跳过音乐和视频播放，麦克风样本仅在内存中检查。保留从启动到 SUMMARY 的原始文本，避免终端自动折行或遗漏行。

```sh
python -B tests/board_smoke/test_verify.py
python tests/board_smoke/verify.py --progress boot.log
python tests/board_smoke/verify.py boot.log
```

退出码 0 表示日志完整且满足检查条件。1 表示日志损坏、缺项或检查失败。使用 `--progress` 时，尚未生成汇总的完整前缀返回 2。若串口丢行，需将缺失的明细和板端计数分别报告，不能补造明细。脚本会列出设备跳过的测试。校验通过仍需单独评估跳过项、实际触摸、音质、无线链路和功耗。

恢复普通固件时显式关闭 `AETHER_UI_SELFTEST` 和 `AETHER_RADIO_SELFTEST`，确认启动日志没有再次进入自测。不同容量主板的镜像和分区对应关系见[硬件说明](../../docs/hardware/io-power-map.zh_CN.md)。
