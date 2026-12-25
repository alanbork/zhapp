# Run the Buildathon-era portable desktop implementation on linux/amd64.
# The supported native Windows build remains at the repository root.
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

# The portable server binds loopback only and works with no network.
CMD ["xvfb-run", "-a", "npm", "test"]
