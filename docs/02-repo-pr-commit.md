# 02 · 仓库协作规范（PR / Commit）

只写已经定下来的规则；还没定的列在最后一节，不要自行发挥。

## 提交信息格式（严格照此，不要自创格式）

### 一、整体结构

- 第一行：`类型: 概述`（无句号，控制在 72 字符内）
- 空一行
- 正文：以 `- 范围: 明细` 为条目，一条一行，可多条

### 二、类型（第一行前缀，只允许这几种）

| 类型 | 含义 |
|---|---|
| `feat` | 新功能 |
| `fix` | 修复 |
| `chore` | 杂务（依赖、配置、清理、版本号） |
| `docs` | 文档 / changelog |
| `refactor` / `perf` / `style` / `ci` | 按需使用 |

### 三、范围（正文条目的前缀）

- 模块路径写法：`/search`、`/blog/`、`/api/` 等；
- 非模块改动写分类：`chore`、`docs`、`build`；
- 同一范围内多条明细可合并一行，用中文分号 `；` 分隔。

### 四、书写规范

1. 用中文描述，代码标识符、路径、命令保留英文原样（如 `base64`、`jekyll-paginate-v2`、`web_version`）；
2. 明细用动宾结构开头（改、修复、新增、删除、移除、同步），不加句号；
3. 版本号变更写在 `chore` 或 `docs` 条目里，如 `web_version → 4.0.0`；
4. 快捷键、特殊符号照原样保留（如 ⌘K / Ctrl+K、ESC）；
5. 第一行是「概述 + 关键卖点」，正文才展开细节，第一行不要带范围前缀。

### 五、输出要求

1. 先输出改动分类清单（确认后再定稿），再输出最终 commit 信息；
2. 最终 commit 信息用下面的 heredoc 形式给出，方便直接执行：

```sh
git commit -m "$(cat <<'EOF'
<这里放 commit 信息>
EOF
)"
```

### 六、示例

```
feat: /search 重做 + 视图/语言图标化 + WEB 4.0.0

- /search: 热门搜索改卡片（图标 + 标签名 + 文章数），版式重排（内容居中、底栏沉底）
- /search: 修复全文检索（base64 正文解码）、相关性排序取前 20、命中字段徽标、无结果建议
- /search: ⌘K / Ctrl+K 聚焦、ESC 后点击重新展开、?keyword= 直接展开结果；语言切换改图标
- /blog/: 视图切换改图标按钮
- chore: 删除配色预览面板与 5 套预览配色；移除 jekyll-paginate-v2 插件与分页配置
- chore: 标签规范化（Vulnhub / Python / Frida）、修复 daily 文章图片、删除 search-box.js
- docs: changelog 新增 12/16 记录并同步 CHANGELOG.md；web_version → 4.0.0
```

## 提交作者

仓库没有全局 `user.email`，提交时用 `-c` 临时指定，不写进 git config：

```sh
git -c user.name="Osama B Clark" -c user.email="57884471+Bin4xin@users.noreply.github.com" commit -m "..."
```

## 提交前检查

1. `make` 零警告；
2. 跑一遍 [01-SKILL.md](./01-SKILL.md) 里的冒烟清单（`make check`）；
3. 动了写入路径（`add` / `done` / `list` 落盘、锁、序号）再加跑 `sudo make e2e`；
4. `git status --short` 确认改动范围与提交信息里的范围一致；
5. 未跟踪的新文件要 `git add`，否则不会进提交；
6. `build/`、`*.o`、`/motdhelp` 已被 `.gitignore` 忽略，不要提交。

## 红线

- 未确认前**不 push**（`origin` → `https://github.com/Bin4xin/motd-notice.git`）；
- 未确认前**不覆盖** `/usr/local/bin/motdctl`；
- 不改全局 / 仓库级 git config；
- 不改 `.git` 历史（删分支、清 reflog、`gc` 等），除非明确要求。

## 历史说明

- 仓库历史曾被清空一次，之后按「一个文件一个提交」重新建立；
- 本文档只写已确认的规则，规则变了就改这里；「待定」里的条目确认后移入正文。

## 待定（确认后再写进本规范）

- 分支命名与分支保护；
- PR 流程、PR 模板、review 与合并策略（squash / merge / rebase）；
- 版本号与 tag 规则（`PROG_VERSION` 目前是 `1.0.0`）。
