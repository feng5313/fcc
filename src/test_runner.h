#pragma once
#include <string>

void initTestRunner(bool testAll, bool autoTest, bool shotMode);
void runAutoTest(double curTime);
bool runShotMode(const std::string& shotOut);
