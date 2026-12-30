# explorer

VS Code의 탐색기처럼 폴더와 파일을 한 트리에서 보는 가벼운 Windows 파일 탐색기.
언어별 구현을 폴더로 나눠 둔다.

| 폴더 | 구현 |
|---|---|
| `c/` | 순수 C + Win32 |

## 빌드 (C)

Visual Studio 2022의 C++ 빌드 도구가 필요하다.

```
c\build.bat
```

`c\explorer-tree.exe`가 만들어진다.

## 사용법

| 조작 | 동작 |
|---|---|
| 폴더 클릭 | 펼치기 / 접기 |
| 폴더 더블클릭, `Enter` | 그 폴더를 최상위로 |
| 파일 더블클릭, `Enter` | 파일 열기 |
| `Alt+←`, `Backspace` | 뒤로 |
| `Alt+→` | 앞으로 |
| `Alt+↑` | 상위 폴더 |
| `F4` | 주소창 |
| `Ctrl+O` | 폴더 열기 |
| `F5` | 새로 고침 (변경은 자동으로도 반영됨) |
| 우클릭 | Reveal in File Explorer, Collapse All, Copy Path, Copy Relative Path, Always on Top |
| 끌기 | 창 이동 |

펼친 폴더의 `A-Z` 버튼은 그 폴더 바로 아래의 정렬 순서를 바꾼다.

설정(마지막 폴더, 정렬, 항상 위, 창 위치)은 실행 파일 옆의 텍스트 파일에 저장된다.
