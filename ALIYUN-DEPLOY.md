# 故事盒：阿里云 ECS 部署与验收

适用：Ubuntu 22.04 / 24.04。先验证内网服务和两个外部 API，再开放网站。
安装脚本不修改阿里云安全组、不会重装系统，不会开放防火墙端口。旧实例已经运行时，
先确认现有域名和访问入口；重新执行脚本会重启服务并切换为本机监听，别在课堂或演示中操作。

## 1. 上传前检查

登录 ECS Workbench 或 SSH，在服务器执行：

    cat /etc/os-release
    sudo ss -ltnp | grep -E ':(80|443|8001|5432)([[:space:]]|$)' || true
    sudo systemctl is-active storybox nginx postgresql

已有故事盒时先备份数据库和原 .env（含密钥，不上传、不发到聊天）：

    sudo sh -c 'umask 077; runuser -u postgres -- pg_dump -Fc storybox > "/root/storybox-$(date +%F-%H%M%S).dump"'
    sudo cp -a /opt/StoryTelling/.env "/root/storybox-env-$(date +%F-%H%M%S).backup"

## 2. Windows 上传（只打包服务文件）

在 Windows PowerShell 切换到 StoryTelling 目录；替换 SSH 用户名和 ECS 公网 IP。
如果 ECS 安全组未开 SSH，优先用 Workbench 上传；若走 SSH，22 仅对管理端可信来源放行。

    $bundle = Join-Path $env:TEMP "storybox-server.tar.gz"
    tar.exe -czf $bundle README.md ALIYUN-DEPLOY.md .env.example requirements.txt setup_server.sh deployment_check.py server.py db.py story.py tts.py storage.py schema.sql cards_seed.json copy_database.py static
    if ($LASTEXITCODE -ne 0) { throw "打包失败" }
    scp $bundle SSH_USER@ECS_IP:storybox-server.tar.gz

在 ECS 的 SSH 会话中：

    sudo install -d -m 755 /opt/StoryTelling
    sudo tar -xzf "$HOME/storybox-server.tar.gz" --no-same-owner --no-same-permissions -C /opt/StoryTelling
    cd /opt/StoryTelling
    sudo bash setup_server.sh

首次输入 DeepSeek API Key，终端不回显。脚本安装 Python 和 PostgreSQL，创建独立
服务用户并启动 systemd 服务。应用只监听 127.0.0.1:8001，PostgreSQL 5432 保持内网。
如果旧数据库存在但 .env 遗失，脚本会停止，不重置数据库密码。

## 3. 不开放公网端口，先验收

在 ECS 上：

    curl -fsS http://127.0.0.1:8001/healthz
    sudo -u storybox-app /opt/StoryTelling/.venv/bin/python /opt/StoryTelling/deployment_check.py check
    sudo journalctl -u storybox -n 80 --no-pager

健康接口只确认进程在回应。check 会实际向 DeepSeek 和 Edge TTS 各发送中、英测试，
验证 PostgreSQL、故事 JSON、MP3 和句子时间戳；DeepSeek 可能产生少量 API 费用。
ECS 本身可部署 Python/Linux 依赖，不需 GPU。需允许 DNS 解析及到 DeepSeek、语音
服务的出站 HTTPS (TCP 443)。Edge TTS 是非官方客户端，若在当前 ECS 地域失败，
先查看失败项，不能用“首页能打开”判断播报正常。若选阿里云语音合成替换，需单独开通服务并适配音色与句级时间戳。

在 Windows 开 SSH 隧道看网页，无需开放 8001：

    ssh -N -L 18001:127.0.0.1:8001 SSH_USER@ECS_IP

浏览器打开 http://127.0.0.1:18001/ 查看官网，点击首页“管理后台”进入 /admin。设备码不在聊天里发送。新盒子需要先录入；
盒子接上 Wi-Fi 后长按约 5 秒显示设备码。录入后重启盒子刷新卡库：

    sudo -u storybox-app /opt/StoryTelling/.venv/bin/python /opt/StoryTelling/deployment_check.py enroll

## 4. 验证通过后，才对公网开放

建议使用独立域名或子域名。中国内地 ECS 正式提供网站前确认 ICP 备案/接入；
DNS 指向当前 ECS 公网 IP。先确认同机已有网站，不覆盖现有 Nginx 站点或证书。
允许安全组入向 TCP 443；只有证书签发 HTTP 校验或 HTTP 跳转需要时才开 TCP 80。
若启用了 UFW，也对应放行 HTTP/HTTPS；不要开放 8001、5432。SSH 22 仅管理来源。

为新域名配好证书，在其 Nginx HTTPS server 块中配置以下 location；不要替换其它站点配置：

    location / {
        proxy_pass http://127.0.0.1:8001;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_set_header X-Forwarded-For $remote_addr;
        proxy_read_timeout 70s;
    }

    sudo nginx -t
    sudo systemctl reload nginx
    sudoedit /opt/StoryTelling/.env

设置 PUBLIC_BASE_URL=https://你的故事盒域名（不加路径或端口）；确认旧 .env 里没有
指向旧 HTTP 的地址，保留 ALLOW_SELF_REGISTRATION=0。保存后：

    sudo systemctl restart storybox
    curl -fsS https://你的故事盒域名/healthz

固件出厂配置仍是旧的测试 HTTP 地址；正式上线前请启用下述域名及 CA 验证。不要把等同密码的设备码
通过旧 HTTP 发到公网。公开上线前需要根据确认后的域名和证书改固件的 SERVER_BASE、
启用证书校验并在盒子上重新刷写。用实机分别测试中英故事、音频和屏幕翻页。

后台站点、盒子出故事、盒子播报分别验收。若是已有实例，替换旧入口前先跑通 HTTPS
和新固件；初次试运行通过前不要清除原数据库、音频或旧版部署。


## 故事盒开通与验收

- 用户不用配置任何 API。官网和管理后台访问同域名的 /api/*；盒子也主动连接同一云服务，后台不直接访问家中的盒子。
- 运营方仅在阿里云服务的 .env 配置 DEEPSEEK_API_KEY、DATABASE_URL、PUBLIC_BASE_URL 等；不要把服务密钥放入网页、固件或部署包。用 deployment_check.py check 验证中英文生成、语音和分页。
- 公开上线前：在 C++/main/server_endpoint.h 写入正式 HTTPS 域名和签发链对应的根 CA PEM，编译后刷入。同一域名写入阿里云 PUBLIC_BASE_URL，确保 HTTPS 下 /、/api/*、/box/*、/story、/audio/* 都由同一服务处理。旧 HTTP 地址不用于正式用户。
- 新设备开通：让盒子连 Wi-Fi，短按两下看设备令牌；管理员用上文 enroll 命令登记。用户不执行命令，只在官网「管理后台」输入令牌。后台显示对应盒子的在线状态和最近一次发出已认证请求的时间。
- 未连 Wi-Fi 时，用户长按操作键 10 秒开启热点，再用手机连 StoryBox-XXXX。若没自动打开配网页，用手机浏览器打开 http://192.168.4.1。盒子连 Wi-Fi 后，短按两下看令牌；就绪时短按一下讲故事、长按 2 秒清除本轮；长按 10 秒重新配网。