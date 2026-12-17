# 长流回归测试

在插件根目录使用 C++11 编译器运行。测试用轻量适配层代替 MESA、Kafka、cJSON 和载荷内容分析，实际调用插件的逐包采集、内存池、基础统计、IAT、Burst、窗口、序列和 FFT 代码。保留断言，编译时不要定义 NDEBUG。

```sh
g++ -std=c++11 -Wall -Wextra -O2 -I src -include tests/standalone.h tests/long_flows.cpp src/flow_storage.cpp src/calc_basic.cpp src/calc_iat.cpp src/calc_burst.cpp src/calc_window.cpp src/calc_behavior.cpp src/calc_sequence.cpp src/calc_freq_domain.cpp src/utils/circular_buffer.cpp src/utils/fft.cpp -o tests/long_flows
./tests/long_flows
```

MinGW 可加上 `-static` 并将可执行文件名改为 `tests/long_flows.exe`。合成数据覆盖 512、1000、5000 等容量边界和 10 万包长流，检查 74 个受影响字段、首包与方向时间戳、在线前缀与全流统计、稀疏窗口和 FFT 幅值。

安装了 Python 的 dpkt 时，还可用本地 Ethernet PCAP 验证。脚本按双向五元组分组，每个文件选包数最多的一组，首包方向视为前向。向测试程序传入微秒时间戳、捕获长度、载荷长度和方向。分别对比离线全量和在线前 5000 包的包长序列及 IAT 中位数。该回放不模拟平台分流、超时切流、桥接和序列化。

```sh
python tests/replay.py tests/long_flows example.pcap
```
