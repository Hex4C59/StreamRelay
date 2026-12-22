## ADDED Requirements

### Requirement: FLV Script Tag 以 onMetaData 开头

FLV 封装器 SHALL 在封装元数据 `MediaPacket` 时输出符合 FLV 文件格式的脚本数据：若负载以 AMF0 字符串 `@setDataFrame`（`02 00 0D` 加 13 字节名称）开头，MUST 跳过这 16 字节，Tag 的 DataSize 与 `PreviousTagSize` 按剩余负载计算；不以该前缀开头的负载 MUST 原样输出。封装器 MUST NOT 修改共享负载。

#### Scenario: AC-01 剥离 @setDataFrame 前缀
- **GIVEN** 独立构造的元数据负载 `02 00 0D "@setDataFrame" 02 00 0A "onMetaData" 08 00 00 00 01 00 05 "width" 00 40 94 00 00 00 00 00 00 00 00 09`，时间戳 `0`
- **WHEN** 封装器编码该 Script Tag
- **THEN** 输出字节逐字节等于 Tag Header（TagType `0x12`、DataSize 为剩余负载长度）+ 从 `02 00 0A "onMetaData"` 开始的负载 + `PreviousTagSize = 11 + DataSize`
- **AND** 原 `MediaPacket` 负载字节不变

#### Scenario: AC-02 无前缀或前缀不完整的负载原样输出
- **GIVEN** 以 `02 00 0A "onMetaData"` 开头的负载、长度不足 16 字节且以 `02 00 0D "@set"` 开头的截断负载，以及名称为其他 13 字节字符串的负载
- **WHEN** 封装器分别编码
- **THEN** 三者均原样输出负载，DataSize 等于原负载长度，不越界读取
