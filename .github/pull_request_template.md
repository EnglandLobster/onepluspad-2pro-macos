<!-- 按 CONTRIBUTING.md 逐节填写；不适用的写“不适用”和理由，提交前删掉这段提示。
Fill in every section (CONTRIBUTING.en.md); write "N/A" with a reason where a section does not apply, and delete this comment. -->

设计 issue / Design issue: <!-- 链接（#123），或说明为何不需要 / link (#123), or why not needed -->

## 现象与根因 / Symptom and root cause

<!-- 问 1、2：用户失去了什么及证据（日志、寄存器读数、测量或源码行）；对照哪个参照（真 Mac 或硬件规格 / Linux 驱动）；从现象追到第一次偏离参照的起点 / Q1 & Q2: what users lose with evidence (logs, register readings, measurements or source lines); which reference (real Mac or hardware spec / Linux driver); trace from symptom to the first point of divergence -->

## 改动 / Change

<!-- 问 2、3：改在哪一层、同一根源的其他位置；为何是最少机制（复用、事实唯一、无出处延时/重试/余量）；对照的 Linux 驱动文件与提交或 macOS 组件 / Q2 & Q3: layer changed and other places with the same cause; why this is minimal (reuse, single source of truth, no unsourced delays/retries/margins); Linux driver file and commit or macOS component followed -->

## 自审 / Self-review

<!-- 硬性检查的结果；新会话自审用的模型、最终的 T1–T6 表与结论；未采纳的意见及理由（若相对上一版新增了机制，注明原因） / Result of hard checks; reviewing model, final T1–T6 tables and verdict from a fresh session; objections not taken with reasons (if a revision adds a mechanism, state why) -->

## 验证 / Validation

<!-- 问 4：与问题来路相称的证据（单元测试与审查 / 复现与计数 / 性能三数：改前、改后、本机 Ubuntu 参照）；构建、场景、结果及未测到的部分 / Q4: evidence matched to the problem (unit tests + review / reproducer + counts / before, after and Ubuntu reference numbers); build, scenario, result and what was not tested -->

## AI 协助 / AI assistance

<!-- 实际用的工具和模型及用途，与提交里的 Co-Authored-By 一致；没用写“无” / Tools and models used and what for, matching the Co-Authored-By trailers; "none" if none -->

## 来源与许可 / Sources and licensing

<!-- 导入的代码或固件、原作者、许可、NOTICE 与 pins 的更新；没有写“无” / Imported code or firmware, authors, licences, NOTICE and pins updates; "none" if nothing was imported -->
