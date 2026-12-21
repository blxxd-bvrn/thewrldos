//! The WRLD Browser's ad blocker (was src/apps/adblock.c).
//!  - requests for pictures, scripts, frames and style sheets on known ad / tracking
//!    servers are never made (built-in list plus C:\WRLD\adblock.txt)
//!  - page elements whose class or id looks like an ad slot are hidden
//!  - sites can be allowed ("@@example.com" in the list file); the allow list still wins
//!    in zero tolerance mode
//!  - "Zero tolerance mode" (on by default) also refuses sub-resources whose URL carries
//!    tracking parameters (utm_..., gclid, fbclid, ...) and sub-resources on hosts whose
//!    labels name ad or tracking services (ads.*, tracker.*, analytics.*, ...).
//! Top-level navigation (typing an address, following a link) is never blocked: the C
//! browser only asks adblock_blocks() about sub-resources.
//!
//! The rules are plain functions here; the C interface (src/apps/browser.h: adblock_*)
//! reads the list file and is built for the kernel and for host test programs.

use alloc::vec::Vec;

/// Matched against the end of the host name: "doubleclick.net" also blocks
/// "ad.doubleclick.net" but not "notdoubleclick.net". Entries are registrable
/// domains (or, for a few Google services, the service host itself).
pub const BUILTIN_HOSTS: &[&[u8]] = &[
    // Google advertising, analytics and tag managers
    b"doubleclick.net", b"googlesyndication.com", b"googleadservices.com", b"google-analytics.com",
    b"googletagmanager.com", b"googletagservices.com", b"adservice.google.com", b"adservice.google.ca",
    b"adservice.google.co.uk", b"adservice.google.de", b"adservice.google.fr", b"adservice.google.com.au",
    b"adservice.google.co.jp", b"adservice.google.co.in", b"adservice.google.com.br",
    b"pagead2.googlesyndication.com", b"pagead.l.google.com", b"adwords.google.com",
    b"googleads.googleapis.com", b"admob.com", b"app-measurement.com", b"analytics.google.com",
    b"2mdn.net", b"fundingchoicesmessages.google.com", b"imasdk.googleapis.com",
    // Meta / Facebook pixel and connect
    b"connect.facebook.net", b"pixel.facebook.com", b"an.facebook.com", b"atdmt.com",
    // TikTok analytics / ads
    b"analytics.tiktok.com", b"ads.tiktok.com", b"business-api.tiktok.com", b"log.tiktok.com", b"mon.tiktok.com",
    // Amazon ads and affiliates
    b"amazon-adsystem.com", b"assoc-amazon.com", b"advertising.amazon.com",
    // Content recommendation / native ads
    b"taboola.com", b"outbrain.com", b"outbrainimg.com", b"taboolasyndication.com",
    b"revcontent.com", b"mgid.com", b"zergnet.com", b"content.ad", b"adblade.com", b"dianomi.com",
    b"plista.com", b"ligatus.com", b"infolinks.com", b"intellitxt.com",
    b"buysellads.com", b"carbonads.com", b"carbonads.net",
    // Criteo
    b"criteo.com", b"criteo.net", b"criteo-partners.com",
    // Ad exchanges, SSPs, DSPs and viewability/measurement
    b"adnxs.com", b"adnxs-simple.com", b"adsrvr.org", b"pubmatic.com", b"rubiconproject.com", b"magnite.com",
    b"openx.net", b"openx.com", b"casalemedia.com", b"advertising.com", b"bidswitch.net",
    b"smartadserver.com", b"smartclip.net", b"media.net", b"zedo.com", b"indexww.com", b"lijit.com",
    b"sovrn.com", b"contextweb.com", b"spotxchange.com", b"spotx.tv", b"springserve.com", b"tremorhub.com",
    b"gumgum.com", b"undertone.com", b"adform.net", b"adform.com", b"serving-sys.com", b"sizmek.com",
    b"flashtalking.com", b"innovid.com", b"adzerk.net", b"appnexus.com", b"yieldmo.com", b"sharethrough.com",
    b"33across.com", b"teads.tv", b"yieldlab.net", b"conversantmedia.com", b"dotomi.com", b"emxdgt.com",
    b"districtm.io", b"adition.com", b"adhigh.net", b"advertserve.com", b"adlightning.com", b"admixer.net",
    b"ib-ibi.com", b"rlcdn.com", b"tapad.com", b"agkn.com", b"agkn.net", b"turn.com", b"w55c.net",
    b"eyeota.net", b"lotame.com", b"crwdcntrl.net", b"id5-sync.com", b"liadm.com", b"permutive.com",
    b"adsafeprotected.com", b"doubleverify.com", b"moatads.com", b"integralads.com", b"zemanta.com",
    b"adnami.io", b"seedtag.com", b"triplelift.com", b"yieldbird.com", b"freewheel.tv", b"stickyadstv.com",
    b"yandexadexchange.net", b"an.yandex.ru", b"mc.yandex.ru", b"adfox.ru", b"adsystem.com",
    // Pop-under, pop-up, push notification and redirect ad networks
    b"popads.net", b"popmyads.com", b"popcash.net", b"pop-ads.com", b"popunder.net", b"popunder.ru",
    b"propellerads.com", b"clickadu.com", b"adsterra.com", b"ad-maven.com", b"adsco.re",
    b"hilltopads.net", b"onclickads.net", b"adcash.com", b"adskeeper.com", b"adskeeper.co.uk",
    b"bidvertiser.com", b"a-ads.com", b"coinzilla.com", b"udmserve.net", b"ezoic.net", b"ezoic.com", b"ezojs.com",
    b"pushnami.com", b"pushcrew.com", b"pushengage.com", b"izooto.com", b"cleverpush.com",
    b"onesignal.com", b"sendpulse.com", b"push4site.com",
    b"adf.ly", b"adfly.com", b"shorte.st", b"ouo.io", b"adfoc.us", b"bc.vc",
    b"exoclick.com", b"juicyads.com", b"trafficjunky.net", b"trafficstars.com", b"trafficfactory.biz",
    // Affiliate and tracking pixels
    b"awin1.com", b"dwin1.com", b"dwin2.com", b"zenaps.com", b"linksynergy.com",
    b"impactradius-event.com", b"shareasale.com", b"commission-junction.com", b"anrdoezrs.net",
    b"dpbolvw.net", b"jdoqocy.com", b"kqzyfj.com", b"tkqlhce.com", b"emjcd.com", b"ftjcfx.com", b"lduhtrp.net",
    // Analytics, telemetry, session recording, attribution and marketing tags
    b"scorecardresearch.com", b"quantserve.com", b"quantcount.com", b"quantcast.com", b"hotjar.com", b"hotjar.io",
    b"mixpanel.com", b"chartbeat.com", b"chartbeat.net", b"krxd.net", b"bluekai.com", b"demdex.net",
    b"everesttech.net", b"mathtag.com", b"omtrdc.net", b"2o7.net", b"coremetrics.com", b"imrworldwide.com",
    b"statcounter.com", b"histats.com", b"addthis.com", b"sharethis.com", b"optimizely.com",
    b"crazyegg.com", b"mouseflow.com", b"fullstory.com", b"luckyorange.com", b"inspectlet.com",
    b"smartlook.com", b"logrocket.com", b"clicktale.net", b"woopra.com", b"kissmetrics.com", b"kissmetrics.io",
    b"clarity.ms", b"bat.bing.com", b"newrelic.com", b"nr-data.net", b"segment.io", b"segment.com",
    b"amplitude.com", b"heap.io", b"heapanalytics.com", b"branch.io", b"appsflyer.com", b"adjust.com",
    b"kochava.com", b"singular.net", b"flurry.com", b"localytics.com", b"bugsnag.com", b"sentry.io",
    b"rollbar.com", b"datadoghq.com", b"browser-intake-datadoghq.com", b"cloudflareinsights.com",
    b"crashlytics.com", b"gemius.pl", b"gemius.com", b"quantummetric.com", b"speedcurve.com",
    b"hs-scripts.com", b"hs-analytics.net", b"hsforms.com", b"marketo.net", b"mktoresp.com",
    b"pardot.com", b"eloqua.com", b"matomo.cloud",
    b"ads-twitter.com", b"static.ads-twitter.com", b"analytics.twitter.com",
    b"ads.linkedin.com", b"px.ads.linkedin.com", b"snap.licdn.com",
    b"ads.yahoo.com", b"analytics.yahoo.com", b"adtechus.com", b"tr.snapchat.com",
    b"ct.pinterest.com", b"analytics.pinterest.com", b"alb.reddit.com", b"pixel.quora.com",
    b"top.mail.ru", b"top-fwz1.mail.ru", b"ad.mail.ru", b"metrika.yandex.ru",
    b"yahoo-mbcdn.com", b"adroll.com",
    // Crypto-mining / malware-ish scripts
    b"coinhive.com", b"coin-hive.com", b"jsecoin.com", b"cryptoloot.pro", b"crypto-loot.com",
    b"cryptoloot.com", b"webminepool.com", b"minero.cc", b"coinimp.com",
];
/// Path fragments that only ad servers and trackers use. Matched case-insensitively
/// against the path (and query) of sub-resources only.
pub const BUILTIN_PATHS: &[&[u8]] = &[
    b"/pagead/", b"/adserver", b"/ads.js", b"/adsbygoogle", b"/doubleclick/", b"/ad_banner", b"/adframe",
    b"/advert", b"/banner_ad", b"/gampad/", b"/prebid", b"/adview", b"/adclick", b"/ads/banner",
    b"/sponsor-ads", b"/adimage", b"/adimg", b"/adjs", b"/adscript", b"/adtag", b"/ad_tag",
    b"/adunit", b"/ad_unit", b"/ad-slot", b"/adslot", b"/ads/ads", b"/ads.min.js", b"/adsense",
    b"/adservice", b"/adservices", b"/adstream", b"/native-ad", b"/native_ad", b"/nativead",
    b"/sponsored", b"/promo/", b"/promoted", b"/sponsor/", b"/sponsors/",
    b"/tracking/", b"/tracker/", b"/track/", b"/track?", b"/track.js", b"/track.gif", b"/track.php",
    b"/tracking.js", b"/tracking.gif", b"/tracking.php",
    b"/pixel", b"/beacon", b"/telemetry", b"/metrics?", b"/analytics.js", b"/analytics/",
    b"/gtag/js", b"/gtag.js", b"/fbevents.js", b"/fbpixel", b"/hotjar",
    b"/collect?", b"/collect.js", b"/collect.gif", b"/log_event?", b"/popunder", b"/popads",
];
/// Query parameters that mark a sub-resource as a tracker wherever they appear.
pub const TRACKING_PARAMS: &[&[u8]] = &[
    b"gclid", b"dclid", b"gbraid", b"wbraid", b"gclsrc", b"fbclid", b"msclkid", b"yclid", b"mc_eid",
    b"igshid", b"ttclid", b"twclid", b"vero_id", b"wickedid", b"ef_id", b"mkt_tok", b"_hsenc",
    b"_hsmi", b"hsctatracking", b"li_fat_id", b"s_cid",
];
/// Query parameters only refused on third-party sub-resources (first-party sites use
/// "campaign_id" or "ad_id" for their own pages).
pub const TRACKING_THIRD_PARTY_PARAMS: &[&[u8]] = &[
    b"campaign_id", b"placement_id", b"ad_id", b"adset_id",
];
/// Host labels that only ad and tracking services use. The top-level label is never
/// checked (so example.ad is not treated as an ad host).
pub const TRACKING_HOST_LABELS: &[&[u8]] = &[
    b"ad", b"ads", b"adserver", b"adservers", b"adservice", b"adservices", b"adserving", b"adclick",
    b"adtrack", b"adtracker", b"adtrackers", b"adtech", b"adnetwork", b"adnetworks", b"adx",
    b"adsystem", b"adsystems", b"advert", b"adverts", b"advertising", b"advertisement",
    b"sponsor", b"sponsors", b"sponsored", b"promo", b"promos", b"affiliate", b"affiliates",
    b"tracker", b"trackers", b"tracking", b"track", b"analytics", b"telemetry", b"metrics",
    b"pixel", b"pixels", b"beacon", b"beacons", b"popads", b"popunder", b"popunders",
];
/// Class / id names of ad slots (whole word, case-insensitive).
pub const BUILTIN_HIDE: &[&[u8]] = &[
    b"ad", b"ads", b"adv", b"advert", b"adverts", b"advertisement", b"advertisements", b"advertising",
    b"advertiser", b"advertorial", b"ad-banner", b"ad-banner-container", b"ad-container", b"ad-container-wrapper",
    b"ad-slot", b"ad_slot", b"ad-slot-container", b"ad-slot-wrapper", b"ad-unit", b"ad_unit", b"ad-wrapper",
    b"ad_wrapper", b"ad-box", b"ad_box", b"ad_banner", b"ad_container",
    b"adbox", b"adbanner", b"adsbygoogle", b"adsbox", b"ads-container", b"ads-banner", b"ads-wrapper",
    b"ads-leaderboard", b"ads-sidebar", b"ad-leaderboard", b"leaderboard-ad", b"banner-ad", b"banner_ad",
    b"banner-ads", b"banner_ads", b"banner-ad-container", b"sidebar-ad", b"sidebar-ad-container",
    b"top-ad", b"bottom-ad", b"sticky-ad", b"floating-ad", b"popup-ad", b"interstitial-ad",
    b"video-ad", b"video-ads", b"in-article-ad", b"inline-ad", b"article-ad", b"content-ad",
    b"comment-ad", b"footer-ad", b"header-ad", b"masthead-ad", b"right-ad", b"left-ad", b"rail-ad",
    b"ad-rail", b"ad-zone", b"adzone", b"ad-space", b"adspace", b"adspot", b"ad-spot", b"ad-tile",
    b"ad-card", b"ad-item", b"ad-row", b"ad-wrap", b"ad-overlay", b"ad-sticky", b"ad-holder",
    b"ads-holder", b"ad-placement", b"ad_placement", b"adplacement", b"ad-placeholder", b"ad_placeholder", b"adplaceholder",
    b"sponsored", b"sponsored-content", b"sponsored-post", b"sponsored-item", b"sponsored-ad",
    b"sponsored-links", b"sponsored-links-container", b"sponsor", b"sponsor-ad", b"sponsor-box",
    b"sponsor-slot", b"sponsor-ads", b"dfp-ad", b"dfp-slot", b"gpt-ad", b"gpt-slot",
    b"google-ad", b"google-ads", b"google-ad-container", b"google-ads-container", b"google-ad-slot",
    b"google_ads", b"googleads", b"adsense", b"adsense-container",
    b"native-ad", b"native_ad", b"nativead", b"native-ads", b"native-ad-container",
    b"outbrain", b"outbrain-widget", b"outbrain_widget", b"ob-widget", b"taboola",
    b"trc_related_container", b"trc_rbox", b"trc_rbox_container", b"trc_spotlight",
    b"mgid", b"mgid-widget", b"revcontent", b"zergnet", b"adthrive-ad",
];
pub const BUILTIN_HIDE_PREFIX: &[&[u8]] = &[
    b"div-gpt-ad", b"google_ads_", b"google_ads", b"google-ad-", b"ad-slot-", b"adslot", b"ad-banner-",
    b"ad-container-", b"ad-wrapper-", b"ad-unit-", b"ad-box-", b"ad-placeholder-", b"ad-placement-",
    b"adzone-", b"ad-zone-", b"ads-", b"advert", b"dfp-ad-", b"gpt-ad-", b"native-ad-",
    b"sidebar-ad-", b"banner-ad-", b"sponsor-", b"sponsored-", b"taboola-", b"taboola_", b"outbrain-",
    b"trc_", b"ezoic-ad", b"mgid-", b"revcontent-", b"zergnet-",
];

/// What a fresh C:\WRLD\adblock.txt holds.
pub const DEFAULT_LIST: &[u8] = b"; The WRLD Browser ad blocker - your own rules, one per line.\r\n\
;   example.com        block pictures and scripts from example.com and its subdomains\r\n\
;   ##.promo-box       hide elements with class=\"promo-box\"\r\n\
;   ###top-banner      hide the element with id=\"top-banner\"\r\n\
;   @@example.org      allow everything on pages from example.org\r\n\
; Lines starting with ; or ! are comments. Changes apply to the next page you open.\r\n\
; Zero tolerance mode (on by default) also blocks tracking links and ad-named hosts.\r\n\
\r\n";

/// The user's rules, lower case: hosts to block, ".class" / "#id" to hide, sites allowed.
#[derive(Default)]
pub struct Lists { pub hosts: Vec<Vec<u8>>, pub hide: Vec<Vec<u8>>, pub allow: Vec<Vec<u8>> }

/// A rule as the C code kept it: a C string (cut at a NUL), in lower case.
fn rule(s: &[u8]) -> Vec<u8> { s.iter().take_while(|&&c| c != 0).map(|c| c.to_ascii_lowercase()).collect() }

pub fn parse(data: &[u8]) -> Lists {
    let mut l = Lists::default();
    let end = data.len();
    let mut s = 0;
    while s < end {
        let mut e = s;
        while e < end && data[e] != b'\n' && data[e] != b'\r' { e += 1; }
        let (mut a, mut b) = (s, e);
        while a < b && (data[a] == b' ' || data[a] == b'\t') { a += 1; }
        while b > a && (data[b - 1] == b' ' || data[b - 1] == b'\t') { b -= 1; }
        if b > a && data[a] != b';' && data[a] != b'!' && data[a] != b'#' {
            if b - a > 2 && data[a] == b'@' && data[a + 1] == b'@' { l.allow.push(rule(&data[a + 2..b])); }
            else {                                       /* also accept "||example.com^" from adblock lists */
                if b - a > 2 && data[a] == b'|' && data[a + 1] == b'|' { a += 2; }
                if b > a && data[b - 1] == b'^' { b -= 1; }
                if b > a && !data[a..b].contains(&b'/') { l.hosts.push(rule(&data[a..b])); }
            }
        } else if b - a > 3 && data[a] == b'#' && data[a + 1] == b'#' && (data[a + 2] == b'.' || data[a + 2] == b'#') {
            l.hide.push(rule(&data[a + 2..b]));
        }
        s = e;
        while s < end && (data[s] == b'\n' || data[s] == b'\r') { s += 1; }
    }
    l
}

pub fn host_matches(host: &[u8], rule: &[u8]) -> bool {
    let (hl, rl) = (host.len(), rule.len());
    if rl == 0 || rl > hl { return false; }
    if !host[hl - rl..].eq_ignore_ascii_case(rule) { return false; }
    hl == rl || host[hl - rl - 1] == b'.'
}
/// Is `host` one of the built-in or the user's ad servers?
pub fn host_blocked(host: &[u8], l: &Lists) -> bool {
    BUILTIN_HOSTS.iter().any(|r| host_matches(host, r)) || l.hosts.iter().any(|r| host_matches(host, r))
}
/// Does the URL's path (after "scheme://host") look like an ad server's?
pub fn path_blocked(url: &[u8]) -> bool {
    let Some(sep) = url.windows(3).position(|w| w == b"://") else { return false };
    let Some(slash) = url[sep + 3..].iter().position(|&c| c == b'/') else { return false };
    let low: Vec<u8> = url[sep + 3 + slash..].iter().take(511).map(|c| c.to_ascii_lowercase()).collect();
    BUILTIN_PATHS.iter().any(|p| low.windows(p.len()).any(|w| w == *p))
}
/// Does a class/id word name an ad slot?
pub fn word_is_ad(w: &[u8], is_id: bool, l: &Lists) -> bool {
    if w.is_empty() || w.len() >= 64 { return false; }
    let low: Vec<u8> = w.iter().map(|c| c.to_ascii_lowercase()).collect();
    if BUILTIN_HIDE.iter().any(|h| low.eq_ignore_ascii_case(h)) { return true; }
    if BUILTIN_HIDE_PREFIX.iter().any(|p| low.len() >= p.len() && low[..p.len()].eq_ignore_ascii_case(p)) { return true; }
    let mark = if is_id { b'#' } else { b'.' };
    l.hide.iter().any(|h| h.first() == Some(&mark) && h[1..] == low[..])
}
/// Should an element with this class attribute and id be hidden?
pub fn hides(cls: &[u8], id: Option<&[u8]>, l: &Lists) -> bool {
    if let Some(id) = id { if word_is_ad(id, true, l) { return true; } }
    cls.split(|&c| c == b' ' || c == b'\t' || c == b'\n').any(|w| !w.is_empty() && word_is_ad(w, false, l))
}

/// The host part of "scheme://[user@]host[:port]/...". None if there is no authority.
pub fn url_host(url: &[u8]) -> Option<&[u8]> {
    let sep = url.windows(3).position(|w| w == b"://")?;
    let rest = &url[sep + 3..];
    let end = rest.iter().position(|&c| c == b'/' || c == b'?' || c == b'#' || c == b'\\').unwrap_or(rest.len());
    let mut authority = &rest[..end];
    if let Some(at) = authority.iter().rposition(|&c| c == b'@') { authority = &authority[at + 1..]; }
    if authority.is_empty() { return None; }
    if authority[0] == b'[' {
        let close = authority.iter().position(|&c| c == b']')?;
        if close <= 1 { return None; }
        return Some(&authority[1..close]);
    }
    let host = match authority.iter().position(|&c| c == b':') { Some(c) => &authority[..c], None => authority };
    if host.is_empty() { None } else { Some(host) }
}
fn is_http(url: &[u8]) -> bool {
    (url.len() >= 7 && url[..7].eq_ignore_ascii_case(b"http://")) ||
    (url.len() >= 8 && url[..8].eq_ignore_ascii_case(b"https://"))
}
/// Same site for third-party checks: equal hosts, or one is a subdomain of the other.
pub fn same_site(a: &[u8], b: &[u8]) -> bool {
    if a.is_empty() || b.is_empty() { return false; }
    host_matches(a, b) || host_matches(b, a)
}
/// The query string of a URL (without '?' and '#...').
fn url_query(url: &[u8]) -> &[u8] {
    let Some(sep) = url.windows(3).position(|w| w == b"://") else { return &[] };
    let rest = &url[sep + 3..];
    let Some(q) = rest.iter().position(|&c| c == b'?') else { return &[] };
    let after = &rest[q + 1..];
    let end = after.iter().position(|&c| c == b'#').unwrap_or(after.len());
    &after[..end]
}
/// Does the URL carry a tracking query parameter? `third_party` enables the generic
/// campaign/ad parameters that first-party sites may use themselves.
pub fn tracking_query(url: &[u8], third_party: bool) -> bool {
    let q = url_query(url);
    if q.is_empty() { return false; }
    for part in q.split(|&c| c == b'&' || c == b';') {
        let end = part.iter().position(|&c| c == b'=').unwrap_or(part.len());
        let name = &part[..end];
        if name.len() < 2 { continue; }
        let low: Vec<u8> = name.iter().map(|c| c.to_ascii_lowercase()).collect();
        if low.len() > 4 && &low[..4] == b"utm_" { return true; }
        if TRACKING_PARAMS.iter().any(|p| low == *p) { return true; }
        if third_party && TRACKING_THIRD_PARTY_PARAMS.iter().any(|p| low == *p) { return true; }
    }
    false
}
/// Does a host have a label that names an ad or tracking service (e.g. ads.example.com,
/// tracker.example.net)? The public-suffix label itself is not checked.
pub fn host_label_tracking(host: &[u8]) -> bool {
    if host.is_empty() { return false; }
    let labels: Vec<&[u8]> = host.split(|&c| c == b'.').filter(|l| !l.is_empty()).collect();
    if labels.len() < 2 { return false; }
    for l in &labels[..labels.len() - 1] {
        if TRACKING_HOST_LABELS.iter().any(|t| l.eq_ignore_ascii_case(t)) { return true; }
    }
    false
}
/// Is the page itself on the user's allow list?
pub fn page_allowed(page_url: &[u8], l: &Lists) -> bool {
    let Some(h) = url_host(page_url) else { return false };
    l.allow.iter().any(|r| host_matches(h, r))
}
/// Should this sub-resource be refused? `zero` is zero tolerance mode: it adds tracking
/// query parameters and the strict host-label heuristic on top of the host, path and
/// user lists. The page allow list is checked by the caller (or use blocks_page()).
pub fn blocks(url: &[u8], page_url: Option<&[u8]>, l: &Lists, zero: bool) -> bool {
    if !is_http(url) { return false; }
    let Some(host) = url_host(url) else { return false };
    if host_blocked(host, l) || path_blocked(url) { return true; }
    if !zero { return false; }
    let page_host = page_url.and_then(url_host).filter(|h| !h.is_empty());
    let third_party = match page_host {
        Some(ph) => !same_site(host, ph),
        None => true,
    };
    if tracking_query(url, third_party) { return true; }
    if host_label_tracking(host) {
        let own_host = page_host.map_or(false, |ph| ph.eq_ignore_ascii_case(host));
        if !own_host { return true; }
    }
    false
}
/// blocks() plus the allow list; page_url None means the page is unknown.
pub fn blocks_page(url: &[u8], page_url: Option<&[u8]>, l: &Lists, zero: bool) -> bool {
    if let Some(p) = page_url { if page_allowed(p, l) { return false; } }
    blocks(url, page_url, l, zero)
}

/// All the rules (the Security Center shows the count; prefixes are not counted).
pub fn rule_count(l: &Lists) -> usize { BUILTIN_HOSTS.len() + BUILTIN_PATHS.len() + BUILTIN_HIDE.len() + l.hosts.len() + l.hide.len() }

// ---------------------------------------------------------------- the C interface

#[cfg(any(feature = "kernel", feature = "htmldoc"))]
mod ffi {
    use super::*;
    use core::ffi::{c_char, c_int, c_void, CStr};
    use core::ptr::addr_of_mut;

    /// The start of vnode_t (src/include/fs.h); rust_init checks it against the kernel's copy.
    #[repr(C)]
    pub struct NodeHead { pub name: [c_char; 96], pub dir: crate::CBool, pub readonly: crate::CBool, pub data: *mut u8, pub size: u32 }

    #[allow(clashing_extern_declarations)]
    extern "C" {
        fn vfs_resolve(path: *const c_char, cwd: *const c_char) -> *mut NodeHead;
        fn vfs_write_file(path: *const c_char, data: *const c_void, len: u32) -> *mut NodeHead;
        static vfs_generation: u32;
    }

    #[no_mangle]
    pub static mut adblock_enabled: crate::CBool = 1;
    /// Zero tolerance mode: strict tracking-link and host-label checks (default on, persisted
    /// as "adblock_zero" in C:\WRLD\wrld.ini). C's `bool` is an int, matching CBool.
    #[no_mangle]
    pub static mut adblock_zero_tolerance: crate::CBool = 1;
    /// Requests refused since start-up.
    #[no_mangle]
    pub static mut adblock_total: u32 = 0;

    static mut LISTS: Option<Lists> = None;
    static mut LIST_GEN: u32 = 0xFFFF_FFFF;
    static mut LIST_SIZE: u32 = 0;
    const USER_LIST: &CStr = c"C:\\WRLD\\adblock.txt";

    unsafe fn lists() -> &'static Lists { (*addr_of_mut!(LISTS)).get_or_insert_with(Lists::default) }
    /// Reads C:\WRLD\adblock.txt again when it changed (writing the default list first).
    unsafe fn load_user_list() {
        let mut n = vfs_resolve(USER_LIST.as_ptr(), core::ptr::null());
        if n.is_null() {
            vfs_write_file(USER_LIST.as_ptr(), DEFAULT_LIST.as_ptr() as *const c_void, DEFAULT_LIST.len() as u32);
            n = vfs_resolve(USER_LIST.as_ptr(), core::ptr::null());
        }
        if !n.is_null() && LIST_GEN == vfs_generation && LIST_SIZE == (*n).size { return; }
        LIST_GEN = vfs_generation;
        LIST_SIZE = if n.is_null() { 0 } else { (*n).size };
        let l = &mut *addr_of_mut!(LISTS);
        *l = Some(Lists::default());
        if n.is_null() || (*n).dir != 0 { return; }
        let data = if (*n).data.is_null() || (*n).size == 0 { &[][..] } else { core::slice::from_raw_parts((*n).data, (*n).size as usize) };
        *l = Some(parse(data));
    }
    unsafe fn cs<'a>(p: *const c_char) -> &'a [u8] { if p.is_null() { &[] } else { CStr::from_ptr(p).to_bytes() } }
    /// Is the page itself on the allow list?
    #[no_mangle]
    pub unsafe extern "C" fn adblock_page_allowed(page_url: *const c_char) -> crate::CBool {
        if adblock_enabled == 0 { return 1; }
        if page_url.is_null() { return 0; }
        load_user_list();
        page_allowed(cs(page_url), lists()) as crate::CBool
    }
    /// Should a sub-resource (picture, script, frame, style sheet) be refused?
    #[no_mangle]
    pub unsafe extern "C" fn adblock_blocks(url: *const c_char, page_url: *const c_char) -> crate::CBool {
        if adblock_enabled == 0 { return 0; }
        let u = cs(url);
        if !is_http(u) { return 0; }
        if !page_url.is_null() && adblock_page_allowed(page_url) != 0 { return 0; }
        load_user_list();
        let page = if page_url.is_null() { None } else { Some(cs(page_url)) };
        let zero = core::ptr::read_volatile(core::ptr::addr_of!(adblock_zero_tolerance)) != 0;
        if blocks(u, page, lists(), zero) { adblock_total = adblock_total.wrapping_add(1); return 1; }
        0
    }
    /// Should an element with this class and id be hidden?
    #[no_mangle]
    pub unsafe extern "C" fn adblock_hides(cls: *const c_char, id: *const c_char) -> crate::CBool {
        if adblock_enabled == 0 { return 0; }
        load_user_list();
        hides(cs(cls), if id.is_null() { None } else { Some(cs(id)) }, lists()) as crate::CBool
    }
    #[no_mangle]
    pub unsafe extern "C" fn adblock_rule_count() -> c_int { load_user_list(); rule_count(lists()) as c_int }
    #[no_mangle]
    pub unsafe extern "C" fn adblock_reload() { LIST_GEN = 0xFFFF_FFFF; load_user_list(); }

    pub fn node_head_offsets() -> [usize; 4] {
        use core::mem::offset_of;
        [offset_of!(NodeHead, dir), offset_of!(NodeHead, readonly), offset_of!(NodeHead, data), offset_of!(NodeHead, size)]
    }
}
#[cfg(any(feature = "kernel", feature = "htmldoc"))]
pub use ffi::node_head_offsets;

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn rules() {
        let l = parse(b"; comment\r\n||Evil.test^\n@@news.site\n##.Promo-Box\n###top\na/b.com\n  spaced.test \n");
        assert_eq!(l.hosts, [b"evil.test".to_vec(), b"spaced.test".to_vec()]);
        assert_eq!(l.allow, [b"news.site".to_vec()]);
        assert_eq!(l.hide, [b".promo-box".to_vec(), b"#top".to_vec()]);
        assert!(host_blocked(b"ad.doubleclick.net", &l) && !host_blocked(b"notdoubleclick.net", &l) && host_blocked(b"x.EVIL.test", &l));
        assert!(path_blocked(b"https://x.org/js/ADS.JS") && !path_blocked(b"https://x.org/ads"));
        assert!(hides(b"nav promo-box", None, &l) && hides(b"", Some(b"div-gpt-ad-1"), &l) && hides(b"x", Some(b"TOP"), &l));
        assert!(!hides(b"top", None, &l) && !hides(b"header", Some(b"main"), &l));
        assert_eq!(rule_count(&l), BUILTIN_HOSTS.len() + BUILTIN_PATHS.len() + BUILTIN_HIDE.len() + 4);
    }
    #[test]
    fn expanded_hosts() {
        let l = Lists::default();
        for h in [b"ad.doubleclick.net".as_slice(), b"www.google-analytics.com", b"analytics.tiktok.com",
                  b"pixel.facebook.com", b"ib.adnxs.com", b"pagead2.googlesyndication.com",
                  b"cdn.taboola.com", b"static.criteo.net", b"s.amazon-adsystem.com", b"tr.snapchat.com",
                  b"cdn.cloudflareinsights.com", b"connect.facebook.net", b"popads.net", b"adsterra.com",
                  b"ads.tiktok.com", b"outbrainimg.com", b"awin1.com", b"dwin1.com", b"coinhive.com",
                  b"pushnami.com", b"cloudflareinsights.com", b"static.hotjar.com", b"tag.yandexadexchange.net"] {
            assert!(host_blocked(h, &l), "expected blocked: {:?}", core::str::from_utf8(h));
        }
        for h in [b"notdoubleclick.net".as_slice(), b"example.com", b"google.com", b"youtube.com",
                  b"static.example.com", b"amazon.com", b"facebook.com", b"tiktok.com", b"news.example.org"] {
            assert!(!host_blocked(h, &l), "expected allowed: {:?}", core::str::from_utf8(h));
        }
        // registrable-domain matching still applies to the new entries
        assert!(host_blocked(b"sub.analytics.tiktok.com", &l) && host_blocked(b"AD.CRITEO.NET", &l));
        assert!(!host_blocked(b"nottaboola.com", &l) && !host_blocked(b"fakeadnxs.com", &l));
        assert!(BUILTIN_HOSTS.len() > 150);
    }
    #[test]
    fn expanded_paths() {
        for u in [b"https://x.org/pagead/js/adsbygoogle.js".as_slice(), b"https://x.org/gampad/ads?x=1",
                  b"https://x.org/api/adserver", b"https://x.org/a/adframe.html", b"https://x.org/prebid.js",
                  b"https://cdn.x.org/js/ads.js", b"https://x.org/ad_banner.png", b"https://x.org/images/advert.gif",
                  b"https://x.org/banner_ad.jpg", b"https://x.org/sponsored/box.js", b"https://x.org/promo/banner.png",
                  b"https://x.org/tracking/pixel.gif", b"https://x.org/pixel?x=1", b"https://x.org/beacon?id=1",
                  b"https://x.org/collect?v=1", b"https://x.org/gtag/js?id=G", b"https://x.org/analytics.js",
                  b"https://x.org/js/fbevents.js", b"https://x.org/c/hotjar-123.js", b"https://x.org/telemetry/ping"] {
            assert!(path_blocked(u), "expected path match: {:?}", core::str::from_utf8(u));
        }
        for u in [b"https://x.org/ads".as_slice(), b"https://x.org/ad/", b"https://x.org/media/photo.png",
                  b"https://x.org/assets/app.js", b"https://x.org/news/article.html"] {
            assert!(!path_blocked(u), "expected no path match: {:?}", core::str::from_utf8(u));
        }
    }
    #[test]
    fn expanded_hides() {
        let l = Lists::default();
        for c in [b"ad-slot".as_slice(), b"adsbox", b"ads-container", b"google-ad", b"sponsored-post",
                  b"banner-ad-container", b"trc_related_container", b"outbrain-widget", b"native-ad-container",
                  b"sidebar-ad-2", b"taboola-widget", b"div-gpt-ad-123", b"advertorial", b"mgid-widget",
                  b"ad_placement", b"zergnet-1"] {
            assert!(hides(c, None, &l), "expected hidden class: {:?}", core::str::from_utf8(c));
        }
        for c in [b"header".as_slice(), b"main-content", b"navigation", b"adventure", b"loading", b"download"] {
            assert!(!hides(c, None, &l), "expected visible class: {:?}", core::str::from_utf8(c));
        }
        assert!(hides(b"", Some(b"google_ads_iframe_1"), &l) && hides(b"x y", Some(b"ad-slot-top"), &l));
    }
    #[test]
    fn query_tracking() {
        assert!(tracking_query(b"https://x.org/a.js?utm_source=news", false));
        assert!(tracking_query(b"https://x.org/a.js?foo=1&UTM_Campaign=x&bar=2", false));
        for p in ["gclid", "fbclid", "msclkid", "yclid", "mc_eid", "igshid", "ttclid", "twclid", "vero_id", "wickedid"] {
            let u = alloc::format!("https://x.org/a.gif?{}", p);
            assert!(tracking_query(u.as_bytes(), false), "expected tracking param {}", p);
        }
        assert!(tracking_query(b"https://x.org/a.gif?campaign_id=5", true));
        assert!(!tracking_query(b"https://x.org/a.gif?campaign_id=5", false));
        assert!(!tracking_query(b"https://x.org/a.gif?placement_id=5", false));
        assert!(tracking_query(b"https://x.org/a.gif?ad_id=5&x=1", true));
        assert!(tracking_query(b"https://x.org/a.gif?adset_id=5", true));
        assert!(!tracking_query(b"https://x.org/a.gif?page=2&id=5", true));
        assert!(!tracking_query(b"https://x.org/a.gif?utm=1", false));
    }
    #[test]
    fn host_heuristics() {
        for h in [b"ad.example.com".as_slice(), b"ads.example.com", b"adserver.example.com",
                  b"adservice.example.com", b"adservices.example.com", b"adclick.example.com",
                  b"adtrack.example.com", b"tracker.example.com", b"tracking.example.com",
                  b"track.example.com", b"analytics.example.com", b"telemetry.example.com",
                  b"metrics.example.com", b"pixel.example.com", b"beacon.example.com",
                  b"advert.example.com", b"advertising.example.com", b"sponsor.example.com",
                  b"sponsored.example.com", b"promo.example.com", b"affiliate.example.com",
                  b"popads.example.com", b"popunder.example.com"] {
            assert!(host_label_tracking(h), "expected tracking label: {:?}", core::str::from_utf8(h));
        }
        for h in [b"static.example.com".as_slice(), b"cdn.example.com", b"www.example.com",
                  b"api.example.com", b"example.ad", b"media.example.com", b"download.example.com",
                  b"news.example.com", b"localhost", b"example.com"] {
            assert!(!host_label_tracking(h), "expected ordinary host: {:?}", core::str::from_utf8(h));
        }
        assert!(host_label_tracking(b"ADS.Example.COM"));
    }
    #[test]
    fn zero_tolerance_behaviour() {
        let l = Lists::default();
        let page = Some(b"https://example.com/".as_slice());
        // list blocking works with zero tolerance on and off
        assert!(blocks(b"https://ad.doubleclick.net/x.js", page, &l, false));
        assert!(blocks(b"https://example.com/pagead/js/adsbygoogle.js", page, &l, false));
        // tracking parameters are only refused in zero tolerance mode
        assert!(blocks(b"https://cdn.example.com/a.js?utm_source=x", page, &l, true));
        assert!(!blocks(b"https://cdn.example.com/a.js?utm_source=x", page, &l, false));
        assert!(!blocks(b"https://example.com/a.js?utm_source=x", page, &l, false));
        // universal parameters apply even first-party; campaign ids only third-party
        assert!(blocks(b"https://example.com/a.js?fbclid=1", page, &l, true));
        assert!(blocks(b"https://cdn.other.test/a.js?campaign_id=1", page, &l, true));
        assert!(!blocks(b"https://cdn.example.com/a.js?campaign_id=1", page, &l, true));
        assert!(!blocks(b"https://cdn.other.test/a.js?campaign_id=1", page, &l, false));
        assert!(!blocks(b"https://example.com/a.js?campaign_id=1", page, &l, true));
        assert!(!blocks(b"https://static.example.com/a.js?ad_id=1", page, &l, true));
        assert!(blocks(b"https://cdn.other.test/a.js?ad_id=1", page, &l, true));
        // strict host-label heuristic
        assert!(blocks(b"https://ads.example.com/a.js", page, &l, true));
        assert!(blocks(b"https://tracker.other.test/p.gif", page, &l, true));
        assert!(!blocks(b"https://ads.example.com/a.js", page, &l, false));
        assert!(!blocks(b"https://static.example.com/app.js", page, &l, true));
        assert!(!blocks(b"https://cdn.example.com/a.js?x=1", page, &l, true));
        // a page loading from its own ad-named host is not broken
        assert!(!blocks(b"https://ads.example.com/a.js", Some(b"https://ads.example.com/".as_slice()), &l, true));
        assert!(blocks(b"https://ads.example.com/a.js", None, &l, true));
        // allow list wins even in zero tolerance mode
        let al = parse(b"@@example.com\n@@www.trusted.test\n");
        assert!(blocks_page(b"https://ads.example.com/a.js", page, &al, true) == false);
        assert!(!blocks_page(b"https://ads.example.com/a.js", Some(b"https://www.example.com/".as_slice()), &al, true));
        assert!(!blocks_page(b"https://ads.other.test/a.js", Some(b"https://www.trusted.test/".as_slice()), &al, true));
        assert!(blocks_page(b"https://ads.other.test/a.js", Some(b"https://untrusted.test/".as_slice()), &al, true));
        assert!(page_allowed(b"https://www.news.example.com/x", &parse(b"@@news.example.com\n")));
        assert!(!page_allowed(b"https://news.example.com.evil.test/", &parse(b"@@news.example.com\n")));
        // non-http sub-resources and top-level-like inputs are left alone
        assert!(!blocks(b"ftp://ads.example.com/x", page, &l, true));
        assert!(!blocks(b"data:text/plain,hi", page, &l, true));
    }
}
