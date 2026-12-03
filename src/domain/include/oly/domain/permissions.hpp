// OLY · domain —— 权限检查（02 §6 / 04 §5）：三源合一的纯函数。
//   ① 所有权链（隐式超集，I4） ② 会话角色层级 Owner ⊇ Admin ⊇ Member  ③ 显式授权边（M1）
// 准入点唯一：所有命令（04 §2 动作域）在会话/身份域 dequeue 时经由此处，拒绝写 denial 事件。
#pragma once

#include "oly/domain/domain.hpp"

namespace oly::domain {

enum class Action : uint8_t {
    SendMessage,     // 会话成员
    ToolInvoke,      // 会话成员（P15/P17：过工具闸的声明内调用；执行器 M3）
    ReadSession,     // 会话成员
    AddMember,       // Admin+，且目标可交互（Visibility 裁决）
    RemoveMember,    // Admin+；不能移除 Owner
    SetRole,         // Owner；不能改动 Owner 自身
    TransferSession, // Owner
    DirectorControl, // Admin+（pause/step/inject/schedule，11 §1）
    ClockControl,    // Admin+（P32：变速作用域含他人成员时的审批门栏；session 作用域 Owner 即可）
    Rollback,        // Owner（11 §1）
    CompactBoard,    // Owner：压缩投影（改模型可见历史 = 与回滚同级的书写权）
    ConfigSet,       // Admin+（会话级配置，08 §2）；包络钳制在准入点执行
    RecallMessage,   // Admin+（message.recall 标记式撤回，04 §2；作者自撤 M2 放宽）
    ReviewMemory,    // Owner：长期记忆人工审阅（02 §5.4 覆盖层；人工劳动与回滚同级）
    EditCard,        // 卡片所有权链（角色自改走显式授权边，M1 接入 grants）
};

struct Decision {
    bool allow = false;
    std::string reason;   // 拒绝原因（denial 事件的 payload 来源，可审计）

    static Decision ok() { return {true, {}}; }
    static Decision deny(std::string why) { return {false, std::move(why)}; }
};

// 各动作的检查入口（object 在参数中显式给出；ctx 预留配额/包络扩展位）。
// 两个数据源等价：注册表（单写者域内直查）与身份快照（会话 loop 无锁读，01 §1）。
Decision check(const DomainRegistry& reg, Action action, SessionId session, PrincipalId actor,
               PrincipalId target = PrincipalId{}, SessionRole new_role = SessionRole::Member);

// 快照源（F3）：会话授权视图来自快照（SessionAccess），与 principals/personas 同版本——
// 运行期 add_member/set_role 发布新快照后，既有会话的权限裁决立即可见。
// 兼容形态：会话单写者域内直查时传注册表 Session（同形接口）。
Decision check(const IdentitySnapshot& identity, const SessionAccess& session, Action action,
               PrincipalId actor, PrincipalId target = PrincipalId{},
               SessionRole new_role = SessionRole::Member);

Decision check(const IdentitySnapshot& identity, const Session& session, Action action,
               PrincipalId actor, PrincipalId target = PrincipalId{},
               SessionRole new_role = SessionRole::Member);

}   // namespace oly::domain
