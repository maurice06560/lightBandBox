cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release

To generate Data Model
// From root:
clang-uml -g mermaid 

// To generate a SVG file
npx @mermaid-js/mermaid-cli -i Docs/diagrams/mbox_classes.mmd

