// XamlInit.cpp —— XAML 生成代码的承载翻译单元
//
// 唯一职责：包含 XAML 编译器在 MarkupCompilePass2 阶段生成的 MainWindow.xaml.g.hpp。
// 该头文件定义 MainWindowT 的 InitializeComponent / Connect / GetBindingConnector /
// UnloadObject / DisconnectUnloadedObject，并在末尾用
//     template struct MainWindowT<struct MainWindow>;
// 做显式实例化，把上述定义真正落到目标文件里（链接期才有符号）。
//
// 为什么必须单独一个 TU：
//   Pass2 需要本项目的 winmd（CreateWinMD / Link 产出），所以它只能排在 ClCompile
//   之后、Link 之前。若把 .g.hpp 直接包含进普通的 MainWindow.xaml.cpp（ClCompile
//   阶段），全新构建时该文件尚未生成，必然报 C1083。
//   vcxproj 里本文件带 CompilerIteration=XamlGenerated 元数据，MSBuild 会把它和
//   XamlTypeInfo.g.cpp 一起放到 CompileXamlGeneratedFiles（Pass2 之后）编译，
//   因此干净构建也总能拿到刚刚生成的 .g.hpp，不再依赖上一次构建的残留文件。

#include "pch.h"
#include "MainWindow.xaml.h"
#include "MainWindow.xaml.g.hpp"
