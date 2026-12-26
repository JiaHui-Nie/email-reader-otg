# 本地邮箱阅读器

[English](README.md) | 简体中文

C++17 编写的轻量控制台程序，支持 Windows、Linux 和 macOS。直接通过 libcurl 的 IMAP/IMAPS 与 POP3/POP3S 接口读取收件箱，在本机浏览器查看邮件列表和正文。支持按请求间隔自动刷新、手动刷新、常见中文邮件编码和 HTML 邮件图片。以阅读为主：不发送、删除或移动邮件，也不修改其他标记；阅读本身不会改变已读状态，IMAP 账户可在邮件列表右键手动标为已读或未读（会写回服务器）。每个账户可使用 IMAP 或 POP3 协议；POP3 仅读取收件箱、在本地解析正文与附件，不支持文件夹、搜索、已读回写和实时推送。

## 使用

1. 用文本编辑器打开 **程序同目录的 `config.ini`**（如果文件不存在，直接启动一次程序，会自动生成带注释的默认配置），填写 `[imap]` 的 `server`、`username`、`password`。密码通常是邮箱服务商生成的 **IMAP 授权码或应用专用密码**，需要先在邮箱设置中启用 IMAP。使用 POP3 时把该账户的 `protocol` 设为 `pop3`（或改用 `[pop3]` / `[pop3.<名称>]` 段），填写 POP3 服务器并启用 POP3 服务，密码同样是授权码或应用专用密码。也可以直接在下文「设置」介绍的设置界面中填写邮箱账户，保存后立即生效。
2. 核对 `port` 和 `security`。IMAP 通常使用 `port = 993`、`security = ssl`；如果服务商要求 STARTTLS，使用其指定的端口（通常 143）和 `security = starttls`。POP3 对应 `995`（`ssl`）或 `110`（`starttls`、`none`）；在设置界面切换协议时会自动填入对应默认端口。
3. Windows 双击 `email.exe`；Linux、macOS 在终端运行 `./email`。控制台会打印日志及 **http://localhost:8080**，默认自动打开浏览器。保持控制台运行。
4. 点击邮件阅读正文。程序启动时立即读取一次邮件；之后网页向程序请求列表时，若距上次刷新已达 `refresh_interval` 秒则自动读取，否则直接返回当前列表。也可以点击“刷新”绕过间隔立即刷新（鼠标悬浮在刷新按钮上可查看上次成功刷新时间）。账户设置 `idle = true` 且服务器支持 IMAP `IDLE` 时，程序另建一条连接实时等待服务器推送，有新邮件时立即刷新列表。邮件列表每页显示 50 封（刷新时只读取最新 50 封的邮件头，更早邮件的邮件头在加载更多时按页读取并缓存），列表底部显示「已加载 X / 共 Y 封」和「加载更多」按钮，点击后继续加载更早的 50 封；新邮件到达时已加载的旧邮件会保留并合并到列表顶部。侧栏通过 IMAP `LIST` 显示服务器上的文件夹，点击可切换；收件箱、已发送、草稿、已删除邮件、垃圾邮件（按服务器的 SPECIAL-USE 属性或常见中英文名称识别，如“已删除邮件”“垃圾邮件”、Trash、Junk、Spam）使用专属图标单独显示，其余文件夹直接与系统文件夹并列显示在侧栏，并保留服务器自身的层次结构（支持 `/` 分隔的多级目录，按缩进树形展示且子级可展开/折叠）；IMAP modified UTF-7 编码的文件夹名会解码为可读文字，请求时仍使用服务器原始名称。按 **Ctrl+C** 停止服务。窄屏（宽度不超过 800 px）使用单页布局：邮件列表占满屏幕，侧栏通过顶部「文件夹」按钮以左侧抽屉打开；打开邮件后全宽显示正文，点击顶部「返回列表」回到之前的列表滚动位置；设置弹窗同样全屏显示并改为单列表单。

填写示例（请用自己的真实信息替换）：

```ini
[http]
port = 8080
allow_remote = false
access_password =
bind = 0.0.0.0
open_browser = true

[imap]
protocol = imap
server = imap.example.com
port = 993
username = yourname@example.com
password = your_imap_app_password
security = ssl
proxy =
mailbox = INBOX
refresh_interval = 30
max_message_mb = 20
timeout = 30
```

`server` 填主机名，不带 `https://`、`imaps://` 或路径。`config.ini` 保存为 UTF-8，值不加引号；以 `;` 或 `#` 开头的整行是注释，值里面的 `;`、`#`、`=` 保留原样。在设置界面中保存的修改立即生效；手动编辑 `config.ini` 后重新启动程序才会生效。配置项排列顺序与程序内设置界面一致：先 `[http]` 本地服务，再 `[imap]` / `[pop3]` 邮箱账户。

程序启动时，如果找不到 `config.ini`（或 `--config` 指定的文件），会按默认值自动生成一份完整的带注释配置文件（仅本机访问、网页端口 8080、空邮箱账号，之后可正常进入未配置提示页），并在控制台打印生成路径；如果该位置无法写入，则报错退出。已有的配置文件在每次启动时都会按当前版本检查：缺失的键补默认值；非法或越界的值（如端口、刷新间隔、布尔开关）、重复键（只取首次出现的值）、未知键、废弃键（如旧版的 `max_messages`）以及无法解析的行或段会被跳过并使用默认值；`allow_remote = true` 但未设置 `access_password` 时自动降级为 `false`。只要发现上述任一问题，程序会在控制台输出告警（不包含密码），并按最新模板原子重写 `config.ini`（自定义注释和未知段不会保留），然后使用修复后的配置继续启动；若重写失败也仅记录告警，仍使用内存中修复后的配置。内容完整且全部合法的配置不会被改写，原有注释和格式保持不变。

**多账户**：`[imap]` 为默认账户，保持与旧配置完全兼容；需要多个邮箱时，增加 `[imap.<名称>]` 段（如 `[imap.Work]`），每段填写各自的连接与刷新参数。同一段内不允许重复键，不同段之间允许同名键（手动编辑产生重复键时启动检查取第一个值并重写配置）。侧栏顶部账户名右侧的下拉箭头可切换当前账户，一次查看一个账户的邮件；设置弹窗的账户标签页按段名显示。未提供 `[imap]` 时，程序直接使用命名账户。

**POP3 账户**：任一账户可在设置界面的“协议”下拉中选择 POP3，或在 `config.ini` 中设置 `protocol = pop3`（也可使用 `[pop3]` / `[pop3.<名称>]` 段，程序按段名前缀推断协议并自动写入 `protocol = pop3`）。POP3 账户默认端口为 `995`（`ssl`）或 `110`（`starttls`、`none`）；`mailbox` 被忽略且始终为 `INBOX`，`idle` 强制为 `false`。读取时，程序以 `UIDL` 字符串的稳定哈希作为邮件 `uid`（服务器支持 `TOP` 时只取邮件头，否则读取整封）；服务器不支持 `UIDL` 或 `TOP` 时自动回退为邮件序号和整封读取。整封原文在本地按 MIME 结构解析正文、内嵌图片与附件，下载附件和 `.eml` 与 IMAP 账户一致，读取过程不会发送 `DELE` 或修改服务器上的邮件。POP3 账户不支持服务器文件夹、搜索、已读回写与实时推送：侧栏只显示收件箱，搜索框禁用并提示不支持，右键菜单不提供“标为已读 / 标为未读”，列表不显示未读样式；按间隔刷新、手动刷新、新邮件通知仍照常通过轮询工作。协议的切换或账户增删保存后立即生效，切换协议时会按新协议重新连接并读取邮箱。

**搜索**：邮件列表上方的搜索框对当前账户与文件夹执行 IMAP `UID SEARCH CHARSET UTF-8`，匹配主题、发件人、收件人与正文文字，搜索结果与普通列表一样每页 50 封、可继续加载更多，并遵循刷新间隔与已读状态；清空搜索框恢复列表（POP3 账户不支持搜索，搜索框禁用并显示提示，接口返回空结果与说明）。打开邮件后，正文上方的「正文内查找」或 `Ctrl+F` 可在当前正文（HTML 或纯文本）中高亮匹配并前后跳转；查找只匹配当前实际显示的内容，`display:none`、`visibility:hidden`、`opacity:0`、`font-size:0` 或零高度裁剪等隐藏元素（例如为桌面端与手机端各准备一份的隐藏文案、隐藏摘要）会被跳过，不计入匹配总数，也不会出现跳转后看不到高亮的情况。

**滚动条外观**：侧栏、邮件列表、正文阅读区和设置弹窗使用自绘滚动条样式——轨道透明、滑块为半透明圆角细条，浅色主题下侧栏与列表、正文区统一使用深色滑块，深色主题下侧栏改用浅色滑块，HTML 正文 `iframe` 内也注入同样样式（深色邮件同样不出现系统白色轨道）；不支持 `::-webkit-scrollbar` 的浏览器（如 Firefox）降级为 `thin` 细滚动条并保持轨道透明。滚动、拖拽、键盘与触屏行为仍由浏览器原生处理。

**外观主题**：支持浅色与深色界面，可在「设置 → 本地服务 → 外观主题」中选择“跟随系统 / 浅色 / 深色”，也可点击侧栏底部的主题按钮在「跟随系统 → 浅色 → 深色」之间循环切换（按钮图标与提示显示当前模式）；默认跟随系统，偏好保存在当前浏览器，不写入 `config.ini`。浅色主题下侧栏为与主面板一致的白色底，深色模式覆盖侧栏（压暗一档）、邮件列表、阅读区、设置弹窗、登录页、右键菜单与自绘滚动条，并同步原生控件的 `color-scheme`；HTML 邮件正文保持原始配色与排版（不强制反色），纯文本正文跟随主题。切换即时生效，首屏在渲染前应用已保存的主题以避免闪烁，跟随系统时也会随系统深浅色变化实时切换。

**新邮件通知**：可在「设置 → 本地服务 → 新邮件通知」中选择开启（默认关闭），选择开启时才会申请浏览器通知权限；偏好只保存在当前浏览器，不写入 `config.ini`。开启后页面会在现有轮询中同时请求所有已配置账户的最新邮件：首次响应只记录各账户当前的邮件标识作为基线，不补发旧邮件；之后出现基线中未见过的新邮件标识时（IMAP 为新 UID，POP3 为 UIDL 哈希或邮件序号），为每封新邮件弹出系统通知（标题取发件人显示名，没有则用地址或默认称呼；正文为主题，多账户时附加账户名），单次响应最多提示最新 5 封，`tag` 按账户与邮件标识去重。无论当前正在查看哪个账户、文件夹或搜索，只要出现新邮件都会弹出通知；点击通知会聚焦窗口、切换到对应账户与文件夹、清除搜索并打开该邮件（窄屏直接进入阅读页）。关闭开关或浏览器收回权限后会停止请求通知接口并自动恢复为关闭；权限被拒绝或当前访问方式不支持（需通过 `localhost`、`127.0.0.1` 或 HTTPS 访问）时会在开关下方提示原因，不会反复弹窗申请。通知仅在页面保持打开时有效（不是后台推送或 Service Worker）；标签页长时间处于后台时，浏览器可能把定时器降频到约 1 分钟，通知会相应延迟。远程访问未登录时，通知接口与其他接口一样要求已登录会话。

**邮件头与时间显示**：如果邮件带有与 `From` 不同的 `Sender` 头（由他人代发），会在发件人上方用灰色文字显示代发说明。发件人、收件人一行中，用户名（显示名或地址 @ 前的部分）使用黑色，地址与域名保持灰色。邮件时间默认转换为浏览器时区并按 `YYYY-MM-DD HH:mm` 显示；可在「设置 → 本地服务」中选择时区（浏览器时区、UTC 或邮件原始时区），并单独修改时间格式（标记：`YYYY`、`YY`、`MM`、`DD`、`HH`、`hh`、`mm`、`ss`、`A`）。这些显示偏好保存在当前浏览器。

## 设置

侧栏底部的「设置」按钮打开设置弹窗：打开时从正在运行的程序读取当前配置，点击「保存设置」会立即写回 `config.ini` 并在运行中生效，无需重启。保存时保留原有注释和配置项顺序，密码框留空表示保持原密码不变（已保存的密码不会返回浏览器）。账户的连接信息、各项限制、`load_remote_images`、`high_fidelity`、`idle`、协议（IMAP / POP3）以及新增或移除 `[imap.*]` / `[pop3.*]` 账户都会立即应用到正在运行的服务；修改邮箱连接或切换协议会在后台重新连接并读取邮箱。修改 `[http]` 的 `port`、`allow_remote`、`access_password` 或 `bind` 会立即重新绑定 HTTP 监听：网页会等待新端口就绪并自动切换过去；若新端口或监听地址无法绑定，程序会记录错误并在 `config.ini` 中恢复为之前的监听设置。校验失败的值会在弹窗内提示错误，`config.ini` 保持不变；修改访问密码会让所有已登录的浏览器会话失效。时区、时间格式、外观主题和新邮件通知属于浏览器偏好，只保存在当前浏览器。

| 配置项 | 说明 |
| --- | --- |
| `[http] port` | 本地网页端口，默认 8080；占用时更换 |
| `allow_remote` | 是否为局域网其他设备开放网页访问，默认 `false`，只监听 `127.0.0.1` |
| `access_password` | 开放远程访问时的登录密码；`allow_remote = true` 时必须填写，设置界面保存时会拒绝缺少密码的配置，手动编辑后启动则自动将 `allow_remote` 降级为 `false` 并重写配置 |
| `bind` | 远程访问时监听的 IP 地址，默认 `0.0.0.0`（监听所有网卡），也可填本机某个网卡的 IP；仅接受 IP 地址 |
| `open_browser` | 是否启动时自动打开默认浏览器，`true` 或 `false` |
| `protocol` | 账户协议：`imap`（默认）或 `pop3`；`[pop3]` / `[pop3.<名称>]` 段未填写时自动推断为 `pop3`，也可在设置界面的“协议”下拉中切换 |
| `[imap] server` | 邮箱服务器主机名或 IP 地址（IMAP 服务器；POP3 账户填写 POP3 服务器） |
| `port` | IMAP 端口，默认 `993`（`ssl`）或 `143`（`starttls`、`none`）；POP3 默认 `995`（`ssl`）或 `110`（`starttls`、`none`） |
| `username` | 邮箱账号，通常是完整邮箱地址 |
| `password` | 邮箱授权密码，保存在本地配置文件中 |
| `security` | `ssl`（加密直连）、`starttls`（强制升级加密）；`none` 供本地测试服务器使用 |
| `proxy` | 邮箱服务器代理，默认空：遵循 `http_proxy` / `https_proxy` / `ALL_PROXY` / `no_proxy` 环境变量；可填代理 URL（如 `http://127.0.0.1:7890`）或 `none` 禁用代理；本机地址始终直连 |
| `mailbox` | IMAP 邮件文件夹，默认 `INBOX`；非 ASCII 文件夹名需填写服务器使用的 IMAP 名称；POP3 忽略此键，始终读取 `INBOX` |
| `refresh_interval` | 最小刷新间隔，单位秒，1–86400；网页请求列表时若距上次刷新达到该间隔才读取邮箱，启动时立即刷新一次；手动刷新不受此限制 |
| `max_message_mb` | 单封邮件正文与内嵌图片的下载上限（不含附件），默认 20 MB |
| `max_attachment_mb` | 单个附件的下载上限，默认 50 MB，范围 1–2048 |
| `timeout` | 每次邮箱请求超时秒数，默认 30；IMAP 一次刷新通常包含两次请求 |
| `load_remote_images` | 每个账户独立设置；`false`（默认）不加载 HTML 中的外链图片与 CSS 外链背景，`true` 直接加载 |
| `high_fidelity` | 每个账户独立设置；`true` 启用高保真 HTML 预览（外链 CSS、网络字体、内联 SVG、VML / Outlook 条件注释），默认 `false` |
| `idle` | 每个账户独立设置；`true` 且服务器 `CAPABILITY` 含 `IDLE` 时用独立连接实时监听新邮件，收到推送立即刷新（不受刷新间隔限制），服务器不支持时自动回退为请求驱动刷新，默认 `false`；POP3 账户强制为 `false`，仅通过轮询刷新 |

网页地址为 `http://localhost:端口`，也可以访问 `http://127.0.0.1:端口`。默认服务只监听 `127.0.0.1`，仅本机可访问。配置文件和密码不会通过网页接口提供，日志不输出密码。HTML 正文经过清理，在受限制的 iframe 内显示（沙箱仅放开同源读取以便高亮正文内查找结果，并允许弹窗打开链接，仍不启用脚本），不执行邮件脚本；附件只列出名称与大小，按需点击下载（浏览器直接保存，程序不落盘），支持 RFC 2231 的 `filename*` / `filename*0*` 中文及分段文件名。要保存邮件原文，可在打开邮件时按 **Ctrl+S**，或在列表中右键邮件选择“下载邮件原文 (.eml)”；程序以 `BODY.PEEK[]`（POP3 账户使用 `TOP` / `RETR`）读取整封原始邮件（不会标记为已读或删除），浏览器按邮件主题命名保存为 `.eml` 文件，大小受 `max_message_mb` 限制。右键菜单还提供“标为已读 / 标为未读”：通过 IMAP `UID STORE <uid> ±FLAGS.SILENT (\Seen)` 写回服务器并立即更新当前列表与已缓存的搜索结果，不改动其他邮件标记，也不会重建列表或重置滚动位置；远程访问模式下需要已登录会话。POP3 账户不提供这两项菜单，相关接口返回 400 并说明不支持。

**局域网远程访问（可选，默认关闭）**：在 `[http]` 中设置 `allow_remote = true`，同时填写 `access_password`，可再用 `bind` 指定监听的网卡 IP（默认 `0.0.0.0`）。启动后控制台会打印可访问的地址，手机或其他电脑在同一局域网内打开即可，页面会先要求输入访问密码。登录成功后浏览器持有仅存于内存的会话 Cookie（`HttpOnly`、`SameSite=Strict`），关闭程序后自动失效；未登录时除页面、语言包与登录接口外的所有接口都返回 401。程序拒绝跨站 POST（校验 `Origin` / `Sec-Fetch-Site`）以及 Host 中不带端口的外部域名，连续 5 次密码错误会锁定登录 30 秒。远程访问使用明文 HTTP，请只在可信网络中使用；不需要时在设置界面将 `allow_remote` 改为 `false`（保存后立即生效），或手动修改 `config.ini` 后重启程序，或关闭程序即可结束所有会话；在设置界面修改访问密码也会让已登录会话全部失效。

有 HTML 正文时直接显示邮件排版和图片；只有纯文本正文的邮件以纯文本显示。HTML 预览保留清理后的内嵌样式表、内联样式、正文背景、字体、表格间距和图片尺寸，支持响应式 `@media` / `@supports` 规则；不会再统一覆盖邮件的字体、行距或图片比例。支持 `cid:` / `Content-Location` 引用的邮件内嵌图片（含 CSS 和 HTML 背景图）、Base64 Data URI 和 HTTP/HTTPS 外链图片，常见格式包括 PNG、JPEG、GIF、WebP、BMP、AVIF 和 ICO。内嵌图片随邮件下载，在内存中解码，不另存文件。HTML 模式**默认不加载外链图片**，也不执行 CSS 外链背景请求；被拦截的外链图片显示占位文字，点击正文上方的“加载外链图片”可仅在本次会话放开，或在对应账户配置中设置 `load_remote_images = true` 直接加载（会向图片服务器发出请求，可能包含邮件追踪图片；请求不携带本地页面的 Referer）。外链失效、需要登录或被图片服务器限制时，显示替代文字。邮件中的 http/https 链接（以及 HTML 中的 mailto/tel 链接）会在新标签页打开，不携带 Referer；纯文本正文中的网址也会自动转为可点击链接，javascript:、data:、file: 等危险链接会被移除。邮件中的脚本、事件属性、表单和嵌套页面在任何模式下都会被移除。默认模式下外部样式表、网络字体、SVG 与 Outlook 专用的 VML / 条件注释也不渲染；需要更接近原邮件排版时，可在对应账户设置 `high_fidelity = true` 开启高保真模式：保留外链 `<link>` / `@import` 样式表、`@font-face` 网络字体、清理后的内联 SVG（移除脚本、事件属性、`foreignObject` 与外部引用）以及 VML / Outlook 条件注释，并在 iframe 策略中放开外链样式与字体（`style-src` / `font-src`）；普通样式中的外链背景图仍受 `load_remote_images` 开关限制，脚本始终不执行。现代浏览器不解释 VML 与 MSO 条件分支，这些标记只做保留，因此与特定邮件客户端仍可能存在差异。

邮箱配置为空时，网页仍可打开并提示在设置界面中填写邮箱账户，保存后立即生效。连接失败时，控制台和网页显示原因，并按间隔自动重试，已读取的列表保留到下次成功刷新。IMAP 账户读取正文、附件和原文仍使用 `BODY.PEEK`，POP3 账户使用 `TOP` 与 `RETR` 且不发送 `DELE`，因此本地阅读不会自动把服务器邮件标记为已读，也不会删除邮件；只有 IMAP 账户右键手动选择“标为已读 / 标为未读”才会通过 `UID STORE` 修改服务器上的已读状态。

## 文件与运行环境

- `email.exe` / `email`：对应操作系统和 CPU 架构构建的程序，Windows EXE 不能直接用于 Linux、macOS。
- 根目录的 `config.ini`：配置模板，构建时自动复制到程序同目录；已有的运行配置会保留。程序启动时若同目录没有 `config.ini`，会自动生成同样内容的默认配置。
- `web/index.html`：本地网页，须随程序保留 `web` 目录。
- `web/i18n/`：界面语言包。`manifest.json` 列出可用语言，每种语言对应一个 JSON 文件（键名与网页文案一一对应）；新增语言只需添加 JSON 并在清单登记，无需修改 C++ 或 HTML。网页默认按浏览器语言自动选择，可在「设置 → 本地服务 → 界面语言」中切换，偏好保存在当前浏览器。
- `src/`：C++ 源代码。`src/mail.hpp` 定义与协议无关的邮件后端接口（`MailBackend`）及共用的邮件头、文件夹结构；`src/imap.hpp` 为 IMAP 实现，`src/pop3.hpp` 为 POP3 实现（`UIDL` 哈希或序号作为邮件标识，`TOP` 取邮件头、`RETR` 取全文并在本地解析 MIME），`src/mime.hpp` 提供共用的 MIME 分类、解析与解码，`src/backend.hpp` 按账户的 `protocol` 选择后端；`src/main.cpp` 只通过该接口读写邮箱。
- `third_party/`：固定版本的 cpp-httplib 0.18.3、nlohmann/json 3.11.3，均为 MIT 许可证；另附 libcurl 许可证。
- `CMakeLists.txt`：统一构建入口，已替代 `build.bat`。
- `tests/`：使用虚拟 IMAP 与 POP3 邮箱的本地集成测试，不需要真实邮箱密码。

运行时不调用 curl 命令，也不需要 `curl.exe`。账号密码通过 libcurl API 在进程内传递，不进入命令行参数或临时文件。IMAP 与 POP3 连接保留证书和主机名验证；`ssl` 使用加密直连，`starttls` 强制升级加密。

Windows 默认静态构建 libcurl 和编译器运行库，并使用系统 Schannel TLS 与证书库，适合在 Windows 10/11 上通过 U 盘运行，无需附带 libcurl 或 OpenSSL DLL。Linux、macOS 默认链接已安装的 libcurl，运行环境须有对应动态库及受信任的 CA 证书。字符编码在 Windows 使用系统 API，在 Linux、macOS 使用 Iconv。自动打开浏览器在 Linux 使用 `xdg-open`，macOS 使用 `open`；无桌面环境可指定 `--no-browser`。

## 编译

需要 **CMake 3.24+** 和支持 C++17 的编译器。Windows 默认下载并静态构建固定版本 **libcurl 8.24.0**，源码包经过 SHA-256 校验，首次配置需要联网；后续构建复用 `build/_deps`。只构建 IMAP/IMAPS、POP3/POP3S 及 HTTP 代理隧道所需的库，不构建 curl 命令行工具。

Windows，Visual Studio 2022 开发者命令行（安装“使用 C++ 的桌面开发”）：

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --no-tests=error
.\build\Release\email.exe
```

使用 Visual Studio 2026 时，将生成器改为 `"Visual Studio 18 2026"`。Windows 官方发布流程使用 Visual Studio 2022 / MSVC 构建 x64 Release。

Windows，MinGW-w64（将编译器及 `mingw32-make` 所在目录加入 PATH）：

```bat
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Linux，例如 Debian / Ubuntu：

```sh
sudo apt install build-essential cmake libcurl4-openssl-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

macOS 需安装 Xcode Command Line Tools 和 CMake，默认使用系统 SDK 提供的 libcurl、Iconv：

```sh
xcode-select --install
brew install cmake
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Windows 输出通常为 `build/Release/email.exe`（Visual Studio）或 `build/email.exe`（MinGW）；Linux、macOS 为 `build/email`。网页自动复制到程序旁的 `web` 目录，根目录的 `config.ini` 作为模板自动复制到程序同目录。输出目录已有 `config.ini` 时保留原文件，后续构建不会覆盖；请在程序同目录的配置中填写或修改账号。若要恢复默认配置，备份并移走输出目录的 `config.ini` 后重新启动程序（或重新构建）即可，程序会自动生成默认配置。可以把程序、`web`、`config.ini` 和 `licenses` 一起放进 U 盘。

可用 `cmake --install build --config Release --prefix build/portable` 将程序、网页和许可证汇集到 `build/portable/`，再手动放入自己的配置。如果使用动态 libcurl，还需按所选库和平台准备运行时依赖。

可选参数：

- `-DEMAIL_BUNDLED_CURL=OFF`：Windows 改用已安装的 libcurl；需自行提供带 IMAP、IMAPS、POP3、POP3S 和 TLS 的开发库及其依赖，可通过 `CMAKE_PREFIX_PATH` 或 CMake 工具链指定位置。
- `-DEMAIL_BUNDLED_CURL=ON`：Linux、macOS 也从固定版本源码构建静态 libcurl，另需 OpenSSL 开发库；macOS 可通过 `OPENSSL_ROOT_DIR` 指定 Homebrew OpenSSL 路径。静态 libcurl 不等于所有依赖都静态链接。
- `-DEMAIL_STATIC_RUNTIME=OFF`：Windows 使用动态编译器运行库，需自行随程序准备对应运行库。
- 离线构建可预先解压上述 curl 源码，再传入 `-DFETCHCONTENT_SOURCE_DIR_CURL=/path/to/curl-8.24.0`。

测试需要 Python 3.8+，只连接临时虚拟邮箱，不使用真实配置：

```sh
ctest --test-dir build -C Release --output-on-failure
```

也可运行 `python tests/integration.py --exe build/email.exe`，将路径改为自己的构建产物。测试覆盖特殊密码、中文路径与编码、邮件内嵌图片、二进制数据保持、并发请求、刷新、邮件大小限制、未读状态、右键标为已读/未读、退出信号以及 POP3 邮箱（UIDL 哈希标识、TOP 取头、无 UIDL / TOP 回退、能力降级、协议切换与配置推断）。

HTML 排版测试自动使用本机已安装的 Chromium、Chrome 或 Edge，对比原始 HTML 与清理后预览的实际字体、背景、表格和图片尺寸，并检查脚本隔离和清理前的资源请求。没有浏览器时，CTest 跳过该项；也可运行 `python tests/preview.py --browser "浏览器程序路径"`，或用 `python tests/preview.py --serve --port 18082` 在浏览器中查看测试页面。

本地已在 Windows x64（MinGW-w64 / GCC 15.2、Visual Studio 2026 / MSVC 19.52）完成构建、集成测试和浏览器 HTML 预览验证。GitHub Actions 另外使用 Visual Studio 2022、Ubuntu 22.04 和 macOS 15 进行构建与测试，各平台的运行结果以 Actions 页面为准。

若只想预览界面，可运行 `python tests/demo.py --exe build/email.exe`，再打开 `http://localhost:18080`。该模式使用临时配置、虚拟邮件以及端口 18081 的本地图片服务器，不修改本目录的 `config.ini`；可在 HTML 模式检查内嵌和外链图片，按 Ctrl+C 结束。

本程序没有代填真实邮箱信息；首次真实邮箱连接需填写自己的配置。

## GitHub Actions 自动编译

`.github/workflows/build.yml` 在推送任意分支和创建或更新 Pull Request 时自动运行，也可以在 GitHub 仓库的 **Actions → 多平台编译和测试 → Run workflow** 手动启动。

工作流使用 CMake 并行构建以下四种 Release，每种都运行虚拟 IMAP 与 POP3 集成测试、浏览器 HTML 预览测试和 Changelog 脚本测试：

| 平台与架构 | 构建环境和依赖 | Artifacts 名称 | 内部压缩包 |
| --- | --- | --- | --- |
| Windows x64 | Windows 2022、Visual Studio 2022 / MSVC；静态 libcurl 和运行库 | `email-reader-otg-windows-x64` | `email-reader-otg-windows-x64.zip` |
| Linux x64 | Ubuntu 22.04、GCC；系统 libcurl、Iconv | `email-reader-otg-linux-x64` | `email-reader-otg-linux-x64.tar.gz` |
| macOS x64（Intel） | macOS 15 Intel、Apple Clang；系统 SDK 的 libcurl、Iconv | `email-reader-otg-macos-x64` | `email-reader-otg-macos-x64.tar.gz` |
| macOS arm64（Apple Silicon） | macOS 15 arm64、Apple Clang；系统 SDK 的 libcurl、Iconv | `email-reader-otg-macos-arm64` | `email-reader-otg-macos-arm64.tar.gz` |

测试通过后，使用 CMake 安装规则汇集程序、网页和第三方许可证，并加入项目 `LICENSE`、`README.md`、`README.zh-CN.md` 与空白配置模板。可在对应运行页面的 **Artifacts** 下载适合自己平台的产物，保留 14 天。Linux 和 macOS 的程序封装在 `tar.gz` 中，下载后还需解开这一层，以保留可执行权限。各平台任务独立运行，某个平台失败时仍会继续验证其他平台；失败测试的诊断日志另存为 `test-logs-平台-架构`，保留 7 天。Python 测试统一使用 UTF-8 输出，兼容 Windows 执行器的默认语言环境。

Windows 配置 CMake 时会从 curl 官网下载并校验固定版本源码；Linux 链接 Ubuntu 提供的动态 libcurl，运行环境需有对应依赖，例如 `sudo apt install libcurl4 ca-certificates`。macOS 链接系统 libcurl 和 Iconv，不依赖构建机的 Homebrew 库。Linux 包以 Ubuntu 22.04 的系统库为基准，不保证能在更旧的发行版上运行。

## 自动发布正式版本

`.github/workflows/release.yml` 在推送正式版本标签后调用同一套多平台编译测试流程，全部通过后再汇集压缩包并创建 GitHub Release。标签必须为 `v主版本.次版本.修订号`，例如 `v1.0.0`、`v1.2.3`；数字不允许多余的前导零，`v01.0.0`、`v1.0` 和 `v1.0.0-beta` 都不会发布。

本项目仓库为 [JiaHui-Nie/email-reader-otg](https://github.com/JiaHui-Nie/email-reader-otg)。首次配置远程地址时，在本项目目录执行：

```sh
git remote add origin git@github.com:JiaHui-Nie/email-reader-otg.git
git push -u origin main
```

本地尚未初始化 Git 时，先执行 `git init -b main`、`git add .` 和 `git commit -m "feat: 初始化本地邮箱阅读器"`。如果远程已经有 README、许可证或其他提交，应先获取并合并远程历史，再推送。根目录的 `config.ini` 作为公开模板提交，请保持其中的邮箱账号和密码为空，只修改构建产物同目录的运行配置。

代码推送完成后，发布新版本：

```sh
git tag v1.0.0
git push origin v1.0.0
```

可在 GitHub 的 **Actions → 发布正式版本** 查看进度；四个平台的编译和测试全部通过后，**Releases** 页面会提供：

- `email-reader-otg-v1.0.0-windows-x64.zip`
- `email-reader-otg-v1.0.0-linux-x64.tar.gz`
- `email-reader-otg-v1.0.0-macos-x64.tar.gz`
- `email-reader-otg-v1.0.0-macos-arm64.tar.gz`

每份压缩包包含对应平台的 `email.exe` 或 `email`、`web/`、空白 `config.ini`、`licenses/`、项目 `LICENSE`、`README.md`、`README.zh-CN.md` 和 `CHANGELOG.md`。下载解压后，在 `config.ini` 填写自己的邮箱信息即可运行；Linux、macOS 在终端执行 `./email`。工作流使用 GitHub 自动提供的 `GITHUB_TOKEN`，无需另配发布令牌；仓库须允许 Actions 运行。

Changelog 自动读取当前标签的完整提交历史，选出其中版本号低于当前版本的最高正式版本标签，收录该版本到当前版本之间的全部提交，包括合并分支带来的提交。首次发布没有上一正式版本时，收录当前标签的全部历史。变更按 `Fix:`、`Feat:`、`Docs:` 等约定式提交类型分组，保留中文说明、作用域、破坏性变更标记和提交链接；无法识别的提交归入 `Other:`，空分组不显示，并在有上一版本时附上版本对比链接。提交建议使用 `fix: 修复邮件显示`、`feat(ui): 新增界面功能` 等“英文类型前缀 + 中文说明”格式。

生成的 Changelog 同时用于压缩包中的 `CHANGELOG.md` 和 GitHub Release 正文。在 Actions 页面重新运行同一标签的工作流，会更新该版本的正文并替换同名附件。发布工作流会检出完整历史和标签，重跑旧版本时不会把更高版本或当前版本历史之外的标签当作上一版本。
