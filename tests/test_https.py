"""本机TLS输入集成测试，不依赖公网，也不修改系统证书信任。

沿用项目当前FFmpeg证书校验策略，不把传输测试宣称为证书安全验收。
"""
from test_network import main

if __name__ == "__main__":
    main(secure=True)
