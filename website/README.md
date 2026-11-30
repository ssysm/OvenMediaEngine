# `website/` — docs site for the ssysm fork

A minimal [Docusaurus](https://docusaurus.io/) site that publishes this repository's
[`docs/`](../docs) folder, unchanged, to GitHub Pages:
**<https://www.yuan.fm/OvenMediaEngine/>** (`ssysm.github.io/OvenMediaEngine` redirects there, via the account's custom domain)

Upstream renders `docs/` through the separate `OvenMediaLabs/ovenmedialabs.com` site; this
folder is fork-only (upstream has no `website/`), so upstream merges never conflict with it.

## Publishing

`.github/workflows/fork-docs-pages.yml` builds the site on every push to `ssysm` that touches
`docs/` or `website/` (or on a manual run) and deploys it to GitHub Pages. Pull requests that
touch the docs are built (link check) but not deployed.

One-time repository setting: **Settings → Pages → Build and deployment → Source: GitHub Actions**.

The site URL follows the repository's Pages configuration (custom domains included, read with
`actions/configure-pages`). To override it, set the repository variables `DOCS_URL`
(e.g. `https://docs.example.com`) and `DOCS_BASE_URL` (e.g. `/`).

## Local preview

Requires Node 20+.

```bash
cd website
npm ci
npm start          # live preview at http://localhost:3000/OvenMediaEngine/
npm run build      # production build into website/build (fails on broken links)
npm run serve      # serve the production build
```

Edit pages under `docs/` (see [`docs/README.md`](../docs/README.md) for frontmatter,
admonitions and tabs); this folder only holds the site configuration.
