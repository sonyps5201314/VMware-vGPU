#pragma once
#include <stdint.h>

// 只在当前发布连接的启动阶段生效。由目录驱动的管理端一次性指定普通服务账号。
class JKBootOwner {
    uint32_t uid = 0;
    bool taken = false;
    bool retired = false;

public:
    bool assign(uint64_t user) {
        if (uid || retired || user < 501 || user >= 0x80000000ull)
            return false;
        uid = static_cast<uint32_t>(user);
        return true;
    }

    bool matches(uint32_t user) const { return uid && !retired && uid == user; }
    bool open(uint32_t user) {
        if (taken || !matches(user))
            return false;
        taken = true;
        return true;
    }
    bool info(uint32_t user) const { return taken && matches(user); }
    void retire() { retired = true; }
};
