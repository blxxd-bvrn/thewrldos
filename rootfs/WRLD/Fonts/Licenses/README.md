# Bundled fonts and their licences

The WRLD OS ships these free TrueType families in `C:\WRLD\Fonts`. Every
family used for document text includes Regular, Bold, Italic and BoldItalic
TrueType faces so Paint and WordPad can use real bold/italic outlines instead
of synthesising them. The licence text for each family is in this folder
(and the existing Liberation/Noto licence files live one level up in
`C:\WRLD\Fonts`).

| Family | Source | Licence | Files / licence |
|---|---|---|---|
| Liberation Sans / Serif / Mono | [liberationfonts/liberation-fonts](https://github.com/liberationfonts/liberation-fonts) 2.1.5 | SIL Open Font License 1.1 | `Liberation*.ttf`; `../LICENSE.txt` |
| Noto Naskh Arabic | [Google Fonts: Noto Naskh Arabic](https://fonts.google.com/noto/specimen/Noto+Naskh+Arabic) | SIL Open Font License 1.1 | `NotoNaskhArabic-Regular.ttf`; `../OFL-Noto.txt` |
| Lato | [Google Fonts: Lato](https://fonts.google.com/specimen/Lato) (`google/fonts/ofl/lato`) | SIL Open Font License 1.1 | `Lato-*.ttf`; `Lato.txt` |
| PT Sans | [Google Fonts: PT Sans](https://fonts.google.com/specimen/PT+Sans) (`google/fonts/ofl/ptsans`) | SIL Open Font License 1.1 | `PT_Sans-Web-*.ttf`; `PTSans.txt` |
| PT Serif | [Google Fonts: PT Serif](https://fonts.google.com/specimen/PT+Serif) (`google/fonts/ofl/ptserif`) | SIL Open Font License 1.1 | `PT_Serif-Web-*.ttf`; `PTSerif.txt` |
| Crimson Text | [Google Fonts: Crimson Text](https://fonts.google.com/specimen/Crimson+Text) (`google/fonts/ofl/crimsontext`) | SIL Open Font License 1.1 | `CrimsonText-*.ttf`; `CrimsonText.txt` |
| IBM Plex Mono | [Google Fonts: IBM Plex Mono](https://fonts.google.com/specimen/IBM+Plex+Mono) (`google/fonts/ofl/ibmplexmono`) | SIL Open Font License 1.1 | `IBMPlexMono-*.ttf`; `IBMPlexMono.txt` |
| Comic Neue | [Google Fonts: Comic Neue](https://fonts.google.com/specimen/Comic+Neue) (`google/fonts/ofl/comicneue`) | SIL Open Font License 1.1 | `ComicNeue-*.ttf`; `ComicNeue.txt` |
| Courier Prime | [Google Fonts: Courier Prime](https://fonts.google.com/specimen/Courier+Prime) (`google/fonts/ofl/courierprime`) | SIL Open Font License 1.1 | `CourierPrime-*.ttf`; `CourierPrime.txt` |
| Atkinson Hyperlegible | [Google Fonts: Atkinson Hyperlegible](https://fonts.google.com/specimen/Atkinson+Hyperlegible) (`google/fonts/ofl/atkinsonhyperlegible`) | SIL Open Font License 1.1 | `AtkinsonHyperlegible-*.ttf`; `AtkinsonHyperlegible.txt` |
| Ubuntu | [Google Fonts: Ubuntu](https://fonts.google.com/specimen/Ubuntu) (`google/fonts/ufl/ubuntu`) | Ubuntu Font Licence 1.0 | `Ubuntu-*.ttf`; `Ubuntu-UFL.txt` |
| Fira Sans | [Google Fonts: Fira Sans](https://fonts.google.com/specimen/Fira+Sans) (`google/fonts/ofl/firasans`) | SIL Open Font License 1.1 | `FiraSans-*.ttf`; `FiraSans.txt` |
| Space Mono | [Google Fonts: Space Mono](https://fonts.google.com/specimen/Space+Mono) (`google/fonts/ofl/spacemono`) | SIL Open Font License 1.1 | `SpaceMono-*.ttf`; `SpaceMono.txt` |

The Ubuntu Font Licence permits redistribution and bundling of the unmodified
font files; see `Ubuntu-UFL.txt`. The SIL Open Font License permits bundling
and redistribution of the unmodified font files; each `*.txt` file contains
the copyright notice and full licence. The fonts are shipped unmodified from
the Google Fonts repository (static TrueType files with `glyf` outlines, which
the WRLD TrueType engine can read).
