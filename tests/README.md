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

## JSON 字段一致性回归测试

`feature_keys.cpp` 使用相同的 cJSON 测试适配层，实际编译 9 个特征模块，包括协议和载荷统计。需要 zlib 开发库。Linux 下可在插件根目录运行以下命令。

```sh
g++ -std=c++11 -Wall -Wextra -O2 -I src -include tests/standalone.h tests/feature_keys.cpp src/flow_storage.cpp src/calc_*.cpp src/utils/circular_buffer.cpp src/utils/fft.cpp -lz -o tests/feature_keys
./tests/feature_keys
```

Windows 下可使用 MinGW 和 PowerShell。仅测试时加入 `tests/mingw`，其中的包头结构只提供计算函数读取的字段，不能用于解析原始网络包。

```powershell
$files = (Get-ChildItem -Path src/calc_*.cpp).FullName
g++ -std=c++11 -Wall -Wextra -O2 -static -I src -I tests/mingw -include tests/standalone.h tests/feature_keys.cpp src/flow_storage.cpp $files src/utils/circular_buffer.cpp src/utils/fft.cpp -lz -lws2_32 -o tests/feature_keys.exe
./tests/feature_keys.exe
```

测试按数值和字符串分别比较键集合，并检查重复写入、缺失值和真实零值。覆盖 TCP、UDP、单包、单向、空载荷、无方向、相同时间戳、前缀截断、无窗口和关闭子开关。全开时模块共输出 502 个键，另有 22 个入口字段由 `ti_features.cpp` 写入，不在该测试范围内。
