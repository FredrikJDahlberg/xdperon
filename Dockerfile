# For building and testing, on the Ubuntu release the EC2 hosts run.
FROM ubuntu:24.04
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        clang ethtool gcc iproute2 libbpf-dev libc6-dev libxdp-dev linux-libc-dev make \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN make clean all unit build/socket build/datagrams
