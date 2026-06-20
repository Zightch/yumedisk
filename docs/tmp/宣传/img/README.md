# 宣传视频概念图清单

当前已完成并导出 5 张中文概念图预览，文件已落盘到本目录：

- `01-pain-point-wall-cn.png`
- `02-nas-lan-vs-public-network-cn.png`
- `03-yumedisk-solution-reveal-cn.png`
- `04-direct-local-disk-workflow-cn.png`
- `05-ending-brand-card-cn.png`

生成方式：
- 使用 Codex 内置 `image_gen`，不依赖 `OPENAI_API_KEY`
- 通过 `tools/extract_imagegen_session.ps1` 从 Codex 会话 JSONL 中提取 base64 PNG 并导出到本目录

后续如果还要继续用内置生成路径落盘，可直接执行：

```powershell
.\tools\extract_imagegen_session.ps1 `
  -OutputDir .\docs\tmp\宣传\img `
  -Latest 5 `
  -Names @(
    "01-pain-point-wall-cn.png",
    "02-nas-lan-vs-public-network-cn.png",
    "03-yumedisk-solution-reveal-cn.png",
    "04-direct-local-disk-workflow-cn.png",
    "05-ending-brand-card-cn.png"
  ) `
  -Force
```

## 1. `01-pain-point-wall.png`

定位：
- 开场痛点。
- 表达“网盘”和“工作软件”之间隔着一道无形墙。

Prompt：

```text
Use case: ads-marketing
Asset type: 16:9 video concept frame for a desktop-product promo film
Primary request: create a cinematic concept frame showing the pain point that cloud storage and professional software are separated by an invisible wall
Input images: Image 1: YumeDisk app icon as a loose brand reference for color language only
Scene/backdrop: dark graphite background with subtle grid texture, premium technology promo style
Subject: on the left, a cluster of generic cloud-drive app windows and floating file thumbnails; on the right, generic creative-work tools like an image editor, code editor, and video timeline panels; in the center, a thick translucent barrier blocking the workflow
Style/medium: polished motion-graphics key art, a hybrid of sleek UI design, infographic composition, and cinematic 3D rendering
Composition/framing: wide landscape frame, strong center barrier, layered depth, generous negative space, readable silhouette, designed like a storyboard still from a high-end product commercial
Lighting/mood: tense, restrained, intelligent, slightly dramatic rim lighting
Color palette: charcoal black, steel gray, electric cyan, warm amber highlights inspired by the provided icon
Materials/textures: glass panels, soft glow edges, matte UI surfaces, subtle volumetric haze
Constraints: no readable text, no watermarks, no real brand logos, no busy clutter, avoid cartoon look
Avoid: cheesy sci-fi, over-saturated neon, anime, generic stock-photo look
```

## 2. `02-nas-lan-vs-public-network.png`

定位：
- NAS/SMB 方案中段。
- 表达“局域网可用，公网访问失败”。

Prompt：

```text
Use case: ads-marketing
Asset type: 16:9 video concept frame for a desktop-product promo film
Primary request: create a cinematic concept frame showing that a home NAS works inside the local network but fails when accessed from outside over the public internet
Input images: Image 1: YumeDisk app icon as a loose brand reference for color language only
Scene/backdrop: dark premium technology backdrop with subtle grid, abstract network map space
Subject: left side shows a home setup with a router and NAS connected cleanly to a desktop inside a glowing local-network circle; right side shows office and coffee-shop laptops trying to reach the same NAS through the internet but being blocked by red warning nodes, closed ports, and broken packet paths
Style/medium: polished motion-graphics key art, infographic-driven cinematic 3D illustration, not a flat cartoon
Composition/framing: wide landscape frame, clear left-to-right narrative from local success to public-network failure, clean hierarchy, designed like a storyboard still from a high-end product commercial
Lighting/mood: analytical, tense, precise, sleek
Color palette: charcoal black, cool gray, electric cyan for working local paths, warm amber for neutral UI glow, restrained red for blocked paths
Materials/textures: glassy network nodes, luminous connection lines, matte devices, faint volumetric haze
Constraints: no readable text, no watermarks, no real brand logos, no clutter, icons and devices should be generic but immediately understandable
Avoid: childish infographic look, comic style, cheesy sci-fi tunnels, unrealistic fantasy devices
```

## 3. `03-yumedisk-solution-reveal.png`

定位：
- YumeDisk 登场。
- 表达“远程存储直接变成本地磁盘”。

Prompt：

```text
Use case: ads-marketing
Asset type: 16:9 video concept frame for a desktop-product promo film
Primary request: create a cinematic concept frame introducing YumeDisk as the solution, where remote storage becomes a local disk that professional software can use directly
Input images: Image 1: YumeDisk app icon as brand reference for color language and circular symbol logic
Scene/backdrop: premium dark tech environment, minimal but dramatic, subtle grid and atmospheric depth
Subject: a Windows-style desktop workstation with a glowing local drive emerging inside the computer as if remote storage has materialized as a native disk; clean network lines connect from home, office, and coffee-shop nodes into that disk; nearby creative and development software panels can access files directly with no barrier
Style/medium: polished motion-graphics key art, premium product-ad still, UI-infused cinematic 3D illustration
Composition/framing: hero composition, the local disk is the focal point, clear sense of flow from remote network to native desktop storage, wide landscape cinematic framing
Lighting/mood: confident, elegant, breakthrough moment, restrained but exciting
Color palette: charcoal black, deep gray, electric cyan and warm amber as twin brand accents, very limited red
Materials/textures: luminous glass rings, matte metal devices, soft glow data paths, subtle volumetric light
Constraints: no readable text, no watermarks, no real software logos, keep it sleek and believable, avoid clutter
Avoid: cartoon devices, generic corporate stock art, oversaturated cyberpunk, fantasy hologram overload
```

## 4. `04-direct-local-disk-workflow.png`

定位：
- 产品实操爽点。
- 表达“挂盘后像本地盘一样直接编辑文件”。

Prompt：

```text
Use case: ads-marketing
Asset type: 16:9 video concept frame for a desktop-product promo film
Primary request: create a cinematic concept frame showing the practical product demo moment: YumeDisk mounted as a local drive and being used directly by desktop software
Input images: Image 1: YumeDisk app icon as loose brand reference for color and circular motifs
Scene/backdrop: modern desktop workspace in a dark minimal studio, believable Windows-like environment
Subject: a clean desktop monitor shows a file explorer with a newly mounted local drive and nearby software windows directly opening and editing files from it; include hints of folder creation, text editing, and media editing workflows without readable text; a small side panel suggests a lightweight YumeDisk client UI
Style/medium: premium product-ad still, realistic UI mockup fused with cinematic 3D rendering, sleek and believable
Composition/framing: wide landscape, monitor and mounted drive are focal points, secondary panels arranged cleanly, strong visual sense that files are being edited in place with no download-upload detour
Lighting/mood: satisfying, efficient, trustworthy, polished
Color palette: charcoal black, graphite gray, electric cyan and warm amber accents, soft neutral monitor glow
Materials/textures: matte desk, crisp screen glass, subtle reflections, restrained glow lines
Constraints: no readable text, no watermarks, no exact third-party logos, no clutter, keep the UI sharp and realistic
Avoid: exaggerated holograms, cartoon icons, busy cyberpunk scenes, fake futuristic hardware
```

## 5. `05-ending-beta-card.png`

定位：
- 结尾品牌收束。
- 预留后期叠加“内测招募 / 敬请期待 / 二维码”等信息的位置。

Prompt：

```text
Use case: ads-marketing
Asset type: 16:9 ending concept frame for a desktop-product promo film
Primary request: create a closing hero frame for YumeDisk that feels like a premium product reveal and beta invitation, suitable for the end card of a technology promo video
Input images: Image 1: YumeDisk app icon as brand reference for symbol, silhouette, and color language
Scene/backdrop: dark cinematic background with subtle depth, soft particles, faint geometric grid, elegant and restrained
Subject: a central luminous disk-and-network emblem inspired by the provided icon, floating above a matte platform, with subtle orbiting rings and a sense of stable connectivity and local-disk power; leave balanced negative space for later overlay text or QR code in post
Style/medium: premium brand key art, motion-graphics end card, sleek 3D illustration with minimalist tech identity
Composition/framing: symmetrical hero composition, centered symbol, clean lower and side margins for future titles, wide landscape cinematic framing
Lighting/mood: confident, future-facing, trustworthy, not flashy
Color palette: deep charcoal, black, electric cyan, warm amber, tiny neutral highlights
Materials/textures: brushed metal, glowing glass, soft bloom, restrained haze
Constraints: no readable text, no watermark, no clutter, no extra objects beyond brand-supporting forms
Avoid: startup cliché, overdone holograms, cheap neon, posterized gradients, sci-fi chaos
```

## 后续补图方式

如果后续机器已设置 `OPENAI_API_KEY`，可用 `imagegen` CLI fallback 直接重跑并输出到本目录。

建议最终文件名：

- `01-pain-point-wall.png`
- `02-nas-lan-vs-public-network.png`
- `03-yumedisk-solution-reveal.png`
- `04-direct-local-disk-workflow.png`
- `05-ending-beta-card.png`
