#pragma once

#include "compat/ssh_host_store.h"
#include "el/ui.h"
#include "ui/model/view_types.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string>
#include <vector>

namespace dsh::ui {

// 新建/编辑 SSH 主机表单草稿（承载于独立模态弹窗）
struct SshHostEditorDraft {
  bool open = false;
  bool is_new = true;
  bool advanced_open = false;
  std::wstring id;
  std::wstring title;
  std::wstring host;
  std::wstring port = L"22";
  std::wstring user = L"ubuntu";
  std::wstring auth = L"agent";
  std::wstring key_path;
  std::wstring secret;
  std::wstring proxy_jump;
  std::wstring default_remote_dir;
  bool agent_tool_enabled = true;
  bool read_only = false;
  bool from_ssh_config = false;
  std::wstring error;
};

// 主机已知公钥指纹弹窗状态
struct SshFingerprintModalState {
  bool open = false;
  std::string host_id;
  std::wstring host_label;
  std::vector<SshKnownHostKeyUiView> entries;
  std::wstring error;
};

// 新建本地端口转发弹窗草稿
struct SshForwardCreateDraft {
  bool open = false;
  std::wstring host_id;
  std::wstring local_host = L"127.0.0.1";
  std::wstring local_port;
  std::wstring remote_host = L"127.0.0.1";
  std::wstring remote_port;
  std::wstring error;
};

SshHostEditorDraft makeNewSshHostDraft();
SshHostEditorDraft makeEditSshHostDraft(const compat::SshHostProfile& profile);

// 1) 新建/编辑主机模态框（4 行基础区 + 可折叠高级选项 + 紧凑安全开关行）
void renderSshHostEditorDialog(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               el::State<SshHostEditorDraft> draft_st);

// 2) 已知主机密钥指纹查看与清除模态框
void renderSshFingerprintDialog(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::State<SshFingerprintModalState> fp_st);

// 3) 删除主机二次确认模态框
void renderSshDeleteConfirmDialog(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  el::State<std::string> delete_host_id_st);

// 4) 新建本地端口转发模态框
void renderSshForwardCreateDialog(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  const std::vector<compat::SshHostProfile>& hosts,
                                  el::State<SshForwardCreateDraft> fwd_st);

}  // namespace dsh::ui
