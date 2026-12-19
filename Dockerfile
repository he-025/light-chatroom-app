# 轻量聊天室服务端镜像：聊天/语音纯转发 + 网页版 + 在线更新文件
FROM python:3.10-slim

WORKDIR /app
COPY server/requirements.txt ./requirements.txt
RUN pip install --no-cache-dir -r requirements.txt

COPY server/server.py server/index.html ./
# update/ 不进仓库: 构建时建空目录, 发版时用卷挂载或运行时放入 version.json + exe
RUN mkdir -p update

ENV PORT=8000
EXPOSE 8000

HEALTHCHECK --interval=30s --timeout=3s --start-period=5s --retries=3 \
  CMD python -c "import urllib.request;urllib.request.urlopen('http://127.0.0.1:8000/health', timeout=2)"

# 必须提供 CHAT_PASSWORD 环境变量，否则服务端拒绝启动
CMD ["python", "server.py"]
