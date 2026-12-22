#pragma once

namespace dsh::cli {

int cmdInspectHome(int argc, char** argv);
int cmdListModels();
int cmdChat(int argc, char** argv);
int cmdPlugins(int argc, char** argv);
int cmdTestMcp(int argc, char** argv);
int cmdWriteCompatFixture(int argc, char** argv);
int cmdAuditHistory(int argc, char** argv);
int cmdInspectAccount(int argc, char** argv);
int cmdLogin(int argc, char** argv);
int cmdSdkServer(int argc, char** argv);
int cmdAcpServer(int argc, char** argv);
int cmdHeadlessRun(int start_idx, int argc, char** argv);
int cmdProfileDispatch(int argc, char** argv);

}  // namespace dsh::cli
