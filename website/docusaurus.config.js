// @ts-check
//
// Standalone docs site for the ssysm fork of OvenMediaEngine.
//
// Upstream publishes docs/ through the OvenMediaLabs/ovenmedialabs.com site; this fork-only
// site renders the same docs/ folder, unchanged, so the fork can publish its own manual
// (including fork-only features) to GitHub Pages. See website/README.md.
//
// The URL comes from the environment so the GitHub Pages workflow can derive it from the
// repository (https://<owner>.github.io/<repo>/) or a custom domain:
//   DOCS_URL       e.g. https://ssysm.github.io
//   DOCS_BASE_URL  e.g. /OvenMediaEngine/
//   DOCS_REPO_URL  e.g. https://github.com/ssysm/OvenMediaEngine
//   DOCS_BRANCH    e.g. ssysm (for "Edit this page" links)

import {themes as prismThemes} from 'prism-react-renderer';

const url = process.env.DOCS_URL || 'https://ssysm.github.io';
const baseUrl = process.env.DOCS_BASE_URL || '/OvenMediaEngine/';
const repoUrl = (process.env.DOCS_REPO_URL || 'https://github.com/ssysm/OvenMediaEngine').replace(/\/$/, '');
const branch = process.env.DOCS_BRANCH || 'ssysm';

/** @type {import('@docusaurus/types').Config} */
const config = {
  title: 'OvenMediaEngine (ssysm fork)',
  tagline: 'Sub-second latency live streaming server',
  favicon: 'img/favicon.svg',

  url,
  baseUrl,
  trailingSlash: false,

  // Same strictness as the upstream site, so a broken link fails the build
  onBrokenLinks: 'throw',
  onBrokenAnchors: 'warn',

  markdown: {
    mermaid: true,
    hooks: {
      onBrokenMarkdownLinks: 'warn',
      onBrokenMarkdownImages: 'throw',
    },
  },

  themes: [
    '@docusaurus/theme-mermaid',
    [
      '@easyops-cn/docusaurus-search-local',
      /** @type {import('@easyops-cn/docusaurus-search-local').PluginOptions} */
      ({
        hashed: true,
        docsDir: '../docs',
        docsRouteBasePath: '/',
        indexBlog: false,
        indexPages: false,
        highlightSearchTermsOnTargetPage: true,
      }),
    ],
  ],

  i18n: {
    defaultLocale: 'en',
    locales: ['en'],
  },

  presets: [
    [
      'classic',
      /** @type {import('@docusaurus/preset-classic').Options} */
      ({
        docs: {
          // The repository's docs/ folder, as-is
          path: '../docs',
          routeBasePath: '/',
          sidebarPath: './sidebars.js',
          // docs/README.md is the contributor authoring guide, not a manual page (upstream excludes it too)
          exclude: ['README.md'],
          editUrl: `${repoUrl}/edit/${branch}/`,
          showLastUpdateTime: false,
        },
        blog: false,
        pages: false,
        theme: {
          customCss: './src/css/custom.css',
        },
      }),
    ],
  ],

  themeConfig:
    /** @type {import('@docusaurus/preset-classic').ThemeConfig} */
    ({
      colorMode: {
        respectPrefersColorScheme: true,
      },
      navbar: {
        title: 'OvenMediaEngine',
        logo: {
          alt: 'OvenMediaEngine',
          src: 'img/favicon.svg',
        },
        items: [
          {
            type: 'html',
            position: 'left',
            value: '<span class="fork-badge">ssysm fork</span>',
          },
          {
            href: `${repoUrl}/blob/${branch}/CHANGELOG.ssysm.md`,
            label: 'Fork changelog',
            position: 'right',
          },
          {
            href: repoUrl,
            label: 'GitHub',
            position: 'right',
          },
        ],
      },
      footer: {
        style: 'dark',
        links: [
          {
            title: 'This fork',
            items: [
              {label: 'Repository', href: repoUrl},
              {label: 'Fork changelog', href: `${repoUrl}/blob/${branch}/CHANGELOG.ssysm.md`},
            ],
          },
          {
            title: 'Upstream',
            items: [
              {label: 'OvenMediaEngine', href: 'https://github.com/OvenMediaLabs/OvenMediaEngine'},
              {label: 'Official documentation', href: 'https://ovenmedia.com/docs/ome/'},
            ],
          },
        ],
        copyright: 'OvenMediaEngine is developed by OvenMediaLabs (AGPL-3.0). This site documents the ssysm fork.',
      },
      mermaid: {
        theme: {light: 'neutral', dark: 'dark'},
        options: {
          sequence: {wrap: true},
        },
      },
      prism: {
        theme: prismThemes.github,
        darkTheme: prismThemes.dracula,
        additionalLanguages: ['bash', 'json', 'yaml', 'nginx', 'ini', 'cpp'],
      },
    }),
};

export default config;
