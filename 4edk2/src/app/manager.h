#pragma once
#include "update.h"

namespace core {
bool ParseSignedIndex(const std::string &data, Release &release);
bool StageManager(const char *download, const Release &release);
void LaunchManager();
void ConfirmManager();
}
