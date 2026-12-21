# Third-party notices — Slot Surface offline bundle

`res/surface/surface.html` (and the precompiled files under `res/surface/vendor/`) bundle the
following packages from the rc.4 reference checkout (E:/MyWork/Github/dsh, tag dsh-v0.3.0-rc.4):

- react@19.3.1 — MIT — Copyright (c) Meta Platforms, Inc. and affiliates.
- react-dom@19.3.1 — MIT — Copyright (c) Meta Platforms, Inc. and affiliates.
- scheduler@0.28.0 — MIT — Copyright (c) Meta Platforms, Inc. and affiliates.
- @tanstack/react-virtual@3.14.10 — MIT — Copyright (c) 2021-present Tanner Linsley.
- @tanstack/virtual-core@3.17.8 — MIT — Copyright (c) 2021-present Tanner Linsley.

The full MIT license texts are in `LICENSE.react.txt` (React / ReactDOM / scheduler) and
`LICENSE.tanstack-virtual.txt` (TanStack Virtual).

The TanStack ESM bundles externalize `react`, `react-dom` and `@tanstack/virtual-core`; the Surface
import map resolves them to the shared instances already bundled in the page, so React is not duplicated.
