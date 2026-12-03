# APJ2 异常清理扩展

只扩展既有 APJ2 的 128 B 条目类型，bank/schema/CRC/commit 字节规则不变。既有 ACK=1、BEGIN=2 保持原值。CRC 验证通过但 operation 未知时初始化拒写，不将其当可丢弃空洞；APR1/APJ1、未来记录 schema 继续拒绝。首次全清由受控部署另行负责。

每条 entry 均有 `ACK2` magic@0、CRC32(bytes0..119)@120、commit@124；明确 LE 编码，正文124 B先写、最后commit4 B、完整重读一致后启用。任何 cleanup 写/回读错误均视为提交结果不明，store 进入 unready，重启只读重放后才能继续。

| 字节偏移 | TARGET=3 / STARTED=4 / DONE=5 | ACCEPTED=6 / COMPLETE=7 / FAILED=8 root |
| --- | --- | --- |
| 4..35 | op_id ASCII 32 hex | 同左 |
| 36..67 | SHA256 绑定原始全槽与代次，32 B | 36..51 inspection raw16；52..61 targets bitmap10；62..67 FF |
| 68..71 | 0 | 已完整完成数量 u32 |
| 72..75 | slot u32 0..79 | UINT32_MAX，区别于槽位状态 |
| 76..79 | operation u32 | operation u32 |
| 80..95 | 原始槽位 generation token16 | 80..89 done bitmap10；90 error u8；91..95 FF |
| 96..119 | FF | FF |

error 0=none，1=inspection_changed，2=storage_failure。bitmap 使用 slot/8 字节、slot%8 位；targets 必须非空且局限实际槽数，done 必须是 targets 子集，count 必须等于 done 位数。COMPLETE 必须全部 done，FAILED 必须有已知错误。wire 枚举由上层显式映射，不用 C 枚举数值冒充协议。

槽位代次是最近 ACK/BEGIN/DONE 全128B持久条目的 SHA256 前16B，没有历史条目时为16个零。TARGET/STARTED 携带原代次，不改变原始内容绑定。journal 轮转逐字节复制有效条目，代次不变；RAM 索引在新 bank 提交后用单次 rank 映射重建，没有全日志重复 Flash 扫描。

槽位指纹为 SHA256(`"ap-store-corrupt-slot-v2\0"` + slot u32LE + generation16 + 原始完整48KiB)。inspection 为 SHA256(`"ap-store-inspection-v2\0"` + 最新cleanup root的op_id ASCII32/无root时zero32 + targets bitmap10 + 各目标指纹按slot升序)，取前16B编码32hex。它是内容快照标识，不是认证凭证。

新计划接受前先复核所有目标，再写 TARGET，最后写 ACCEPTED root；没有匹配已提交 root 的 TARGET 只是孤立准备条目。接受后每槽再复核，先 STARTED，再12次4KiB擦除/回读，再 DONE，再更新 root 的 done/count，最后 RAM 才设 FREE。重启时 STARTED 重新从该槽首扇区续擦，DONE 补交 root 进度；已完成的槽即使被新录音复用，root bitmap/count仍保留原计划进度。下一槽变化将返回持久 failed 和真实已完成数，不撤销已经完成的槽。

仅保留一个活动或最近终态 root；轮转选择每槽最新条目与最近80ACK，再加最新root，最多161项。新 accepted op更新inspection代次；被淘汰收据的旧inspection请求拒绝，不能重新绑定新的槽。客户端必须保存原op、inspection、targets；断开/取消不能撤销已接受计划。旧正式软件若不认识新操作应拒写，不能回退解释为普通ACK。

存储层不验证手机弹窗：确认由产品设置页完成，SYNC owner限定准备阶段，END后idle owner逐步执行。开始后 Flash 读写不明时，可信意图保留至重启；不因一次读取失败把已部分擦除的槽改成永久不可续擦的 failed。物理掉电与新版本资源仍须实物验证。
