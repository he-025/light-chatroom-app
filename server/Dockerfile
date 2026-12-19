FROM python:3.12-slim

WORKDIR /app

COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY server.py index.html ./
# update/ 不进仓库: 构建时建空目录, 发版时用卷挂载或运行时放入 version.json + exe
RUN mkdir -p update

# Sealos 应用管理里容器端口填 8000, 外网访问选 https
EXPOSE 8000
ENV PORT=8000

CMD ["python", "server.py"]
