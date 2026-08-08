#pragma once
#include "editor.h"

namespace editor {
void updateEditor();
bool editorFrameBuilt();
struct TouchGestureState { bool active=false,panning=false,zooming=false; float startDist=0,startScale=1.f,startX=0,startY=0,startOffsetX=0,startOffsetY=0; int touchPoints=0; };
extern TouchGestureState g_touchGesture;

// Auto-test API
void runEditorAutoTest();
bool editorTestDone();
int editorTestPassCount();
int editorTestFailCount();
}
