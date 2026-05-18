#!/bin/bash

set -e

echo "CH34x MPHSI Master 驱动安装脚本"
echo "================================"

if [ "$EUID" -ne 0 ]; then
    echo "请使用 root 权限运行此脚本"
    exit 1
fi

echo "1. 编译驱动..."
make clean
make

if [ ! -f "ch34x_mphsi_master.ko" ]; then
    echo "编译失败"
    exit 1
fi

echo "2. 安装驱动..."
make install

echo "3. 加载驱动..."
modprobe ch34x_mphsi_master

echo "安装完成！"
echo "使用 'lsmod | grep ch34x' 查看驱动是否加载"
