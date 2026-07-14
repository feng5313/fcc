#pragma once
#include <string>

void initTestRunner(bool testAll, bool autoTest, bool shotMode);
void runAutoTest(double curTime);
bool runShotMode(const std::string& shotOut);
void setTestVideoMode(bool enabled);
void setTestPngMode(bool enabled);
bool runTestVideo(double curTime);
void runTestPng(double curTime);
