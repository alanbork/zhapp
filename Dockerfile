# Run the portable desktop implementation on linux/amd64.
# The native Windows build remains available through build.bat and WDK.
FROM node:24.22.0-bookworm-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        python3 python3-tk xvfb xauth \
    && rm -rf /var/lib/apt/lists/*

ENV PYTHONHASHSEED=0 \
    ZHAPP_PORTABLE_PYTHON=python3

WORKDIR /app
COPY package.json package-lock.json .npmrc ./
RUN npm ci --offline --ignore-scripts --no-audit --no-fund
COPY . .

# Running executes the JavaScript checks and the native Linux Python server
# checks. The portable server binds loopback only and works with no network.
CMD ["xvfb-run", "-a", "npm", "test"]
