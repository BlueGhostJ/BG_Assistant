#ifndef APPVERSION_H
#define APPVERSION_H

#include <QString>
#include <QVector>

// 程序版本号的唯一来源：CMake 通过 target_compile_definitions 注入 BGASSISTANT_VERSION。
#ifndef BGASSISTANT_VERSION
#define BGASSISTANT_VERSION "1.1"
#endif

namespace AppVersion {

// 当前程序版本（例如 "1.1"）。
QString current();

// 解析版本号。兼容 "1.1"、"1.1.0"、"v1.1" 这类写法，只接受数字分段。
// 解析成功返回 true，parts 非空时回填各段数字。
bool parse(const QString &text, QVector<int> *parts = nullptr);

// 数字版本比较：left > right 返回 1，相等返回 0，left < right 返回 -1。
// 任一版本号无效时返回 0（调用方应先用 parse 判断有效性）。
int compare(const QString &left, const QString &right);

// candidate 是否为合法的、严格高于 baseline 的版本。
// 任一版本号无效时一律返回 false（无效版本号不能触发更新）。
bool isNewer(const QString &candidate, const QString &baseline);

} // namespace AppVersion

#endif // APPVERSION_H
