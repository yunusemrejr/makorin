# UI, UX and copywriting slop

A field guide to 400 patterns, with 2,000 examples and a practical edit for each pattern.

**Start with the reader’s job.** A pill around “12 min read” can make a date or duration look clickable. A pill around “Berlin ×” lets someone see and remove an active filter. The shape earns its place when it helps explain what the person can do.

**Apply the same test to words.** A customer reading a delivery notice needs to know if the date is tentative. The writer’s difficulty opening a spreadsheet belongs in a separate message to the person who can fix it.

## Find a pattern

| Range | Area | Topics |
|---|---|---|
| V01–V50 | [Visual design](#visual-design) | [Shapes and borders](#shapes-and-borders) · [Layout and hierarchy](#layout-and-hierarchy) · [Color, light and texture](#color-light-and-texture) · [Typography and reading](#typography-and-reading) · [Icons, illustration and photography](#icons-illustration-and-photography) |
| W01–W50 | [Websites and product pages](#websites-and-product-pages) | [Heroes and first impressions](#heroes-and-first-impressions) · [Page structure and sections](#page-structure-and-sections) · [Product views and demonstrations](#product-views-and-demonstrations) · [Proof and credibility](#proof-and-credibility) · [Navigation, footers and calls to action](#navigation-footers-and-calls-to-action) |
| P01–P50 | [Product workflows](#product-workflows) | [Navigation and findability](#navigation-and-findability) · [Controls and actions](#controls-and-actions) · [Forms and validation](#forms-and-validation) · [Search, filters and selection](#search-filters-and-selection) · [Dialogs, onboarding and settings](#dialogs-onboarding-and-settings) |
| D01–D50 | [System states and data](#system-states-and-data) | [Loading, progress and recovery](#loading-progress-and-recovery) · [Feedback, errors and notifications](#feedback-errors-and-notifications) · [Dashboards and metrics](#dashboards-and-metrics) · [Charts and comparisons](#charts-and-comparisons) · [Tables, records and exports](#tables-records-and-exports) |
| A01–A50 | [Devices, access and motion](#devices-access-and-motion) | [Mobile and responsive layouts](#mobile-and-responsive-layouts) · [Keyboard and focus](#keyboard-and-focus) · [Readable and assistive interfaces](#readable-and-assistive-interfaces) · [Motion and performance](#motion-and-performance) · [Language, formats and localization](#language-formats-and-localization) |
| C01–C50 | [Copywriting and voice](#copywriting-and-voice) | [Empty marketing language](#empty-marketing-language) · [Formulaic sentence structures](#formulaic-sentence-structures) · [Inflated business and technical prose](#inflated-business-and-technical-prose) · [Tone and human behavior](#tone-and-human-behavior) · [Instructions, labels and microcopy](#instructions-labels-and-microcopy) |
| T01–T50 | [Audience boundaries and documents](#audience-boundaries-and-documents) | [Assistant and production residue](#assistant-and-production-residue) · [Uncertainty, evidence and disclosure](#uncertainty-evidence-and-disclosure) · [Placeholders, metadata and private context](#placeholders-metadata-and-private-context) · [Reports, proposals and manuals](#reports-proposals-and-manuals) · [PDFs, slides and exported documents](#pdfs-slides-and-exported-documents) |
| R01–R50 | [Trust, commerce and communication](#trust-commerce-and-communication) | [Pricing, checkout and subscriptions](#pricing-checkout-and-subscriptions) · [Consent, privacy and manipulation](#consent-privacy-and-manipulation) · [AI features and generated content](#ai-features-and-generated-content) · [Email, notifications and support](#email-notifications-and-support) · [Domain-specific failures](#domain-specific-failures) |

[Worked edits](#worked-edits) · [Where information belongs](#where-information-belongs) · [Review checklist](#review-checklist)

Each row gives five examples of one pattern. Treat them as cues for inspection. A familiar phrase, component or layout alone proves nothing about quality or authorship.

## Worked edits

| Situation | Before | Edit |
|---|---|---|
| Article header | Four outlined capsules for date, author, topic and reading time. Only the topic opens a page. | Put the author, date and reading time on one ordinary line. Style the topic as a link. |
| Dashboard | Every metric sits in a heavily rounded white card with a thick colored left border, shadow, icon tile and miniature graph. | Align the values in one row. Put units beside each value. Mark the one exception with “Over target” and a visible cue. Keep a trend only if it informs the decision. |
| Product landing page | A floating “Welcome” chip, “Unlock the future of work” and two buttons labeled “Explore” and “Discover.” | “Plan shifts across stores.” Show a real schedule and offer “View a sample rota.” |
| Landing-page footer | “Crafted with care using Inter, React and Tailwind.” | Delete the sentence. Leave useful links such as support and contact. A type specimen or design portfolio can justify a separate colophon. |
| Internal draft becomes client proposal | “I’m not sure if the second workshop is included.” | Resolve the scope with the owner before release. If it remains open, say “The quoted price covers one workshop. A second workshop requires a separate quote” only if that boundary is confirmed. |
| Operations report | “This is not verified. I may be wrong.” | Where the source gap matters, write “Two meters stopped reporting at 14:10. The total excludes both from that point.” If the doubt refers only to an unused anecdote, cut the anecdote. |
| Public announcement | “I couldn't verify the founder’s graduation year, but here’s the polished version.” | Drop the irrelevant biography detail and open with the announcement. Send any research question separately. |
| Manual | “Simply click the beautiful green button below to effortlessly complete the process.” | “Select **Export CSV**. The file downloads to your device.” |
| Payment timeout | “Oops! Something went wrong. Try again.” | “We couldn’t confirm payment. Check your order status before paying again.” Offer a working **Check order status** action. |
| Filtered table | “No records yet. Create your first invoice!” | “No invoices match these filters.” Offer **Clear filters** and preserve the current search. |
| Bulk operation | “Are you sure?” | “Archive all 248 matching records? This includes 223 records outside this page.” Label the action **Archive 248 records**. |
| Assistant handoff | “Done! I sent the updated proposal.” The system only created a draft. | “Proposal drafted. It hasn’t been sent.” Offer **Review draft**. |
| Progress report | “We have successfully made significant progress on multiple fronts.” | “Nine of 12 sites passed the import test. The remaining three need a new device list.” |
| Technical failure | “Error 500. Failed to execute operation.” | “The export failed. Your report is still open.” Add a retry action if safe and a reference the support team can use. |

The scenarios above use illustrative details. In real copy, every number, capability, action and assurance must match the actual situation.

## Where information belongs

| If the information… | Put it… | Example |
|---|---|---|
| Changes the decision | Beside the decision | “Billed annually” beside the monthly equivalent. |
| Changes how a figure should be read | Beside the figure | “Estimate based on 9 of 12 sites.” |
| Explains how to reproduce a result | In a method note or appendix | Sampling dates, inclusion rules and calculation method. |
| Helps someone recover from a failure | At the point of failure | File size limit and an action to choose another file. |
| Requires the author or approver to act | In the review channel | “Confirm the installation date before release.” |
| Helps maintain the implementation | In the appropriate technical record | Component name, build details and diagnostic output. |
| Has a real attribution or disclosure requirement | In the required location | License credit, scope limitation or applicable notice. |
| Does none of those jobs and adds no intentional character | Leave it out | The writer’s self-assessment or unused design rationale. |

**When uncertainty matters, keep it visible.** If a claim cannot be supported, verify it, narrow it, omit it or pause publication. Removing “I think” from an unsupported claim can make the result more misleading.

## Visual design

### Shapes and borders

| Pattern | Five examples | Practical edit |
|---|---|---|
| **V01** Pill-shaped labels | Article dates · Author names · Invoice numbers · Section eyebrows · Read times | Set metadata as quiet text. Reserve capsules for a useful distinction such as a removable filter. |
| **V02** Heavy left borders and accent bars | Thick blue stripe on every card · Rainbow rails on KPIs · Accent bar beside every H2 · Quote line on ordinary prose · Stripe plus tinted warning plus icon | Remove the rail first. Keep one marker when readers must find exceptions quickly. |
| **V03** Oversized corner radii | Round spreadsheet cells · Bulbous text inputs · Scalloped list rows · Capsule paragraph boxes · Screenshots with corners clipped off | Choose corners at the scale of the object. Keep dense shared edges straight. |
| **V04** Corner collisions | Child peeks through parent · Same radius on inset layers · Square image on rounded edge · Border cuts through avatar · Focus outline sliced at corners | Check the silhouette at actual size. For concentric corners, subtract the inset from the outer radius. |
| **V05** False controls | Chip with no action · Underlined decoration · Chevron to nowhere · Raised static total · Toggle-shaped status | Give passive information a different silhouette from interactive controls. |
| **V06** Box inside box | Panel around a single card · Frame around an already framed image · Outlined label in outlined input · Card per bullet · Inset panel around one sentence | Remove one boundary at a time until the grouping becomes ambiguous. |
| **V07** Redundant separators | Rule below a boxed header · Grid gap plus vertical rule · Border along a shadow · Bullets between boxed tags · Hairline through a color change | Use one separation cue per relationship. |
| **V08** Ornamental geometry | Corner brackets · Floating plus signs · Registration crosses · Diagonal corner cuts · Decorative node connectors | Let marks indicate something real such as a crop, connection or selection. |
| **V09** Inconsistent shapes | Oval portraits next to hexagons · Squircle buttons and sharp inputs · Mixed tag ends · Random arch crops · One bespoke corner per card | Choose shape families by role and repeat them predictably. |
| **V10** Clumsy outlines | Double seams between rows · Patchy dashed containers · Unaligned inset strokes · Bright outlines around every icon · Half-visible rings on dark panels | Inspect shared edges at normal zoom and give focus the clearest outline. |

### Layout and hierarchy

| Pattern | Five examples | Practical edit |
|---|---|---|
| **V11** Excessive cards | One card per fact · One tile per setting · One box per link · One panel per sentence · One floating row per file | Use a list, table or paragraph when items belong to one reading sequence. |
| **V12** Arbitrary bento grid | Biggest tile holds trivia · Tiny price tile · Random spans · Empty squares for symmetry · Reading order jumps columns | Size areas by the work they support. Check the order in a single column. |
| **V13** Blank space as spectacle | Opening banner takes two screens · Half-empty modal · Oversized section gaps · One line per viewport · Spacer before search results | Bring the next useful choice into view. Preserve room around genuinely distinct groups. |
| **V14** Cramped clusters | Filters touch results · Units cling to values · Icons crowd labels · Actions touch destructive controls · Captions merge with body text | Make space within a group smaller than space between groups. |
| **V15** Competing focal points | Two equal primary actions · Bright ad over task · Huge counter above title · Alert-colored brand slogan · Pulsing help button over editor | Choose the first thing a reader should see. Reduce competing emphasis. |
| **V16** Unclear ownership | Caption midway between images · Orphaned field hint · Total nearer next table · Menu detached from trigger · Checkbox between two labels | Move each dependent item closer to its owner. |
| **V17** Alignment drift | Body misses title edge · Numbers wander by digit count · Cards use different gutters · Mixed baseline and center alignment · Icons shift text starts | Establish shared edges and baselines. Align quantities by place value. |
| **V18** Forced equality | Equal heights leave holes · Long title shrinks to fit · Empty feature column · One-word testimonial stretched wide · Descriptions padded to three lines | Allow variation unless alignment supports comparison. |
| **V19** Centering by reflex | Centered terms · Centered long bullets · Centered form labels · Centered address columns · Centered multi-line errors | Give scanning tasks a stable reading edge. Center short standalone statements when useful. |
| **V20** Decorative hierarchy | Huge section number · Tiny actual heading · Bold introductory filler · Critical limit in a footnote · Price suffix larger than price | Read only the largest text. It should carry the page’s most useful meaning. |

### Color, light and texture

| Pattern | Five examples | Practical edit |
|---|---|---|
| **V21** Default gradient | Purple-blue hero · Cyan-violet button · Pink-orange title · Rainbow divider · Gradient icon plate | Use a solid starting color. Add a gradient where it belongs to the image or identity. |
| **V22** Ambient blobs | Blurred corner orb · Neon pool under laptop · Aura behind text · Cloud behind pricing · Moving mesh under a form | Remove the layer and compare the legibility of the foreground. |
| **V23** Glass everywhere | Frosted footer · Transparent dialog · Translucent field · Blurred table row · Glass on glass | Give reading surfaces a stable background across all scroll positions. |
| **V24** Shadow inflation | Floating paragraph · Black halo on badge · Double card shadow · Shadow under every row · Hover lift on disabled item | Map depth to overlap or interaction. Keep ordinary content on the page. |
| **V25** Texture filler | Dot grid behind copy · Blueprint lines behind pricing · Noise on small text · Scan lines over photos · Faux paper on dashboards | Keep texture out of reading and measurement areas. |
| **V26** Meaningless rainbow | Different color per noun · Random avatar colors suggesting roles · Multicolor bullet rows · One hue per identical action · Unexplained chart palette | Choose a reason for each distinction. Reuse the same key throughout. |
| **V27** Conflicting semantics | Red success · Green delete · Amber ordinary text · Blue links mixed with blue labels · Reversed status colors across pages | Make status and action meanings consistent. Pair color with language or a symbol. |
| **V28** Low contrast | Silver instructions on white · Muted price terms · Gray-on-gray axes · Faint placeholders as labels · Thin white copy over photos | Inspect the weakest text against its actual background, including changing images. |
| **V29** Neglected dark mode | Black logo disappears · White rectangle around art · Glowing white borders · Inverted product photos · Unreadable native menus | Check each surface and asset in both themes, including browser controls. |
| **V30** Highlight overload | Every keyword colored · Multiple highlighted clauses · Fluorescent body links · Bold tinted paragraphs · Confetti around routine totals | Highlight the difference, exception or action that matters most. |

### Typography and reading

| Pattern | Five examples | Practical edit |
|---|---|---|
| **V31** Display type everywhere | Poster-size form heading · Huge empty-state slogan · Giant greeting · Full-screen price digits · Headline-scale breadcrumb | Scale type to the decision and viewing distance. |
| **V32** Tiny essential type | Microscopic units · Fine-print renewal · Unreadable image credit · Miniature chart key · Shrunken mobile disclaimer | Prioritize the smallest information people need to act. |
| **V33** Tracking as decoration | Spaced-out dates · Letterspaced paragraphs · Crushed lowercase headings · Wide-tracked button verbs · Separated serial numbers | Restore normal letter spacing where recognition or copying matters. |
| **V34** Font collage | Script for emphasis · Monospace dates without purpose · Third face for quotes · Novelty numerals · Font change mid-button | Assign a purpose to each face. Remove changes that carry no meaning. |
| **V35** Fake technical voice | Monospace marketing copy · Slash-prefixed headings · Bracketed ordinary words · Terminal prompts on a bakery site · Version numbers as decoration | Use technical notation where a reader can actually interpret or use it. |
| **V36** Heavy-handed emphasis | Entire bold paragraphs · Bold every noun · Italic instructions · Underlined nonlinks · All-caps sentences | Use emphasis to make a skim tell the right story. |
| **V37** Broken wraps | Stranded currency symbol · Unit on next line · Split surname in a label · Single hanging word in hero · Broken product code | Test natural wrapping and keep short meaningful pairs together. |
| **V38** Fragile line length | Edge-to-edge essay · Narrow tower of prose · One word per line · Fixed breaks on phones · Paragraph inside tiny sidebar | Let the container adapt to language and screen width. |
| **V39** Inconsistent type roles | Same size for title and hint · H3 louder than H1 · Link styled as a heading · Caption bolder than finding · Small print used for errors | Give repeated roles a repeatable visual treatment. |
| **V40** Unreadable numbers | Dancing timer widths · Ambiguous O and 0 · Tiny superscript cents · Decimals in different columns · Letterspaced bank references | Use legible figures and stable digit widths for comparisons and live values. |

### Icons, illustration and photography

| Pattern | Five examples | Practical edit |
|---|---|---|
| **V41** Icon obligation | Rocket for speed · Shield for trust · Sparkles for anything new · Lightning for productivity · Brain for every AI action | Remove generic icons unless they help distinguish choices. |
| **V42** Icon containers | Pastel square per bullet · Circle around every arrow · Gradient disc behind a check · Double-ring feature glyph · Tiny badge behind a badge | Keep a container when it defines a target or group. |
| **V43** Mixed icon language | Filled next to outline · Emoji beside thin strokes · Different optical sizes · Mismatched corner styles · Random stroke weights | Use consistent visual weight. Reserve variants for deliberate state changes. |
| **V44** Ambiguous symbols | Wand for rewrite or run · Star for rating or favorite · Cloud for upload or sync · Trash for archive · X for cancel or erase | Label ambiguous actions, especially those with lasting consequences. |
| **V45** Generic stock photography | Handshake close-up · People pointing at glass · Anonymous call center · Empty skyscraper · Team cheering at laptop | Show the real object, place or process when it helps a decision. |
| **V46** Synthetic defects | Garbled package text · Impossible reflections · Melted tools · Duplicate people · Inconsistent machinery | Inspect consequential details at full size. Replace misleading imagery. |
| **V47** Decorative 3D | Floating chrome knot · Isometric cubes · Plastic coin stack · Orbiting app tiles · Inflated cartoon cursor | Use perspective to explain physical form or spatial relationships. |
| **V48** Crop damage | Cut-off product port · Face behind text · Missing axis labels · Caption baked into edge · Watermark sliced in half | Set the focal point per crop and review the narrowest viewport. |
| **V49** Illustration noise | Confetti on failure · Mascot blocking work · Oversized empty-state art · Scene repeated in every section · Competing illustration styles | Match the image’s scale and tone to the reader’s situation. |
| **V50** Unhelpful diagrams | Arrows both ways everywhere · Decorative dotted paths · Nodes without labels · Cloud at every boundary · All lines cross centrally | Draw one relationship per view and label what actually moves. |

[Back to index](#find-a-pattern)

## Websites and product pages

### Heroes and first impressions

| Pattern | Five examples | Practical edit |
|---|---|---|
| **W01** Mystery headline | The future is here · Work reimagined · Make it happen · Go beyond · A better way | Name the task and audience. “Schedule shifts for multiple stores.” |
| **W02** Eyebrow clutter | Introducing · Welcome to · Official website · Next generation · The platform | Delete the line unless it changes how the headline should be read. |
| **W03** Badge parade | New launch · Version 2.0 · Now live · Beta access · Fresh update | Keep one relevant change with a date or a link to details. |
| **W04** Forced headline trick | Last word in cursive · Rotating audience noun · Underlined random adjective · Gradient verb · One colored period | Put the most informative words in the headline itself. |
| **W05** Split-screen reflex | Copy beside empty laptop · Text next to abstract orb · Phone mockup without app · Portrait with no identity · Stock image beside signup | Use the second half for evidence or let the first half have the room. |
| **W06** Repeated promise | Title says fast · Subtitle says speedy · Badge says instant · Button says accelerate · Caption says save time | Replace repetition with the mechanism or a measured result. |
| **W07** Delayed entry | Loading logo before text · Language gate despite saved choice · Mandatory welcome video · Click to enter · Splash before a second hero | Open on usable content and keep introductions skippable. |
| **W08** Undefined audience | For everyone · For modern teams · For ambitious people · For creators and beyond · For businesses of all sizes | Describe the person with the problem and their circumstances. |
| **W09** Floating decoration | Unattached avatars · Fake message bubbles · Drifting cursor names · Random dollar amounts · Loose checkmarks | Anchor each annotation to the specific thing it explains. |
| **W10** Action mismatch | Buy opens a survey · Try opens sales calendar · Watch opens signup · Download opens a blog · Explore opens checkout | Match the label to the immediate destination. |

### Page structure and sections

| Pattern | Five examples | Practical edit |
|---|---|---|
| **W11** Template sequence | Unneeded logo strip · Three generic benefits · Unrelated testimonial band · Dummy comparison grid · Closing slogan repeat | Arrange sections around the questions a buyer actually asks. |
| **W12** Section preambles | Discover our features · Explore the benefits · Get to know us · See what we offer · Learn why we stand out | Use a specific heading or start directly with the content. |
| **W13** Forced groups of three | Invented third benefit · Two ideas merged into one · One feature split in three · Vague catch-all tile · Duplicated feature with new icon | Count distinct useful ideas before choosing the layout. |
| **W14** Alternating filler | Repeated laptop angles · Image mirrored every row · Same feature restated · Illustration for each tiny paragraph · Long zigzag of short claims | Group related facts. Give complex features the space for a demonstration. |
| **W15** FAQ dumping | Core price hidden · Eligibility buried · Cancellation obscured · Contact route concealed · Setup requirements tucked away | Move decision-critical answers to the relevant decision. |
| **W16** Fake questions | Why are we amazing? · Ready to transform? · Why settle for less? · Is this the future? · Can it really be this easy? | Use questions that come from actual objections or remove the section. |
| **W17** Empty timelines | Founding myth without dates · Every year labeled growth · Future milestones shown as delivered · Arbitrary dots · Timeline ending in “You” | Show dated changes with consequences for the audience. |
| **W18** Decorative process | Discover · Imagine · Create · Elevate · Thrive | Explain what people provide, what happens and what they receive. |
| **W19** Orphaned content | Feature without access path · Logo without relationship · Quote without speaker · Diagram without caption · Sample without explanation | Add enough context to interpret each item or cut it. |
| **W20** Repeated conversion blocks | Signup after every paragraph · Sticky duplicate CTA · Inline email plus popup · Footer form beside same form · Banner over existing trial button | Put actions where intent changes or returning to the action is costly. |

### Product views and demonstrations

| Pattern | Five examples | Practical edit |
|---|---|---|
| **W21** Fake application | Impossible chart values · Buttons that do nothing · Made-up integrations · Fabricated notifications · Unreleased feature shown as live | Show the current workflow. Label concepts and samples where readers might confuse them with reality. |
| **W22** Unreadable screenshots | Whole desktop in a thumbnail · Severe perspective tilt · Tiny labels under glare · Blurred key result · Phone inside laptop inside browser | Crop to the task and provide a larger view when useful. |
| **W23** Faux browser chrome | Traffic lights on every image · Invented URL bar · Tabs with lorem ipsum · Double window frame · Decorative scrollbar | Remove the frame unless browser context matters. |
| **W24** Demo without payoff | Typing with no result · Import with no preview · Chart with no source · Editor with no output · Search with no matches shown | Demonstrate one input, one action and a recognizable result. |
| **W25** Perfect-data illusion | All users named Alex · Every task complete · Identical transaction sizes · No long filenames · All trends rising | Choose plausible examples that include ordinary variation and exceptions. |
| **W26** Unclear interactivity | Inert play triangle · Screenshot with real tooltip · Prototype accepts input then resets · Carousel dots baked into image · Fake dropdown arrow | Make the demo operable or clearly present it as an image. |
| **W27** Code as wallpaper | Random imports · Unrelated language · Unreadable terminal · Pseudocode sold as runnable · Decorative green logs | Use a small working example with a visible outcome. |
| **W28** Misleading comparison | Different zoom levels · Before photo deliberately dark · Changed input data · Mismatched time spans · Old version given worse settings | Hold conditions steady and disclose relevant differences. |
| **W29** Asset inconsistency | Old product name · Previous navigation · Changed button wording · Wrong language · Desktop instructions over mobile screen | Check the assets against the release and audience being described. |
| **W30** Demo friction | Sound starts on load · Autoplay skips key step · No replay · Forced full screen · Video-only feature explanation | Give users control and a quick text route to the same answer. |

### Proof and credibility

| Pattern | Five examples | Practical edit |
|---|---|---|
| **W31** Anonymous praise | “Game changer” from J. · “Amazing” from CEO · “Love it” from user · “Five stars” from client · “Incredible” from founder | Use an approved, attributable account of a specific change. Respect legitimate anonymity. |
| **W32** Invented precision | 98.7% happier · 10x impact · 3.2 seconds saved · 99.99% reliable · 42% more productive | Supply a defensible measure, baseline, period and scope or drop the number. |
| **W33** Empty counters | Coffees consumed · Lines written · Ideas sparked · Smiles created · Pixels perfected | Measure something the buyer cares about or remove the counter. |
| **W34** Logo laundering | Vendor shown as client · Event sponsor as partner · Trial user as endorsement · Press mention as award · Integration as customer | Label the actual relationship and use approved marks. |
| **W35** Unsupported status | Industry leading · Number one · World class · Best in market · Gold standard | Name the comparison and evidence or describe a capability. |
| **W36** Trust stickers | Handmade verified seal · Generic shield · Invented award ribbon · Unlinked review stars · Decorative certification badge | Show a verifiable credential with its scope when it matters. |
| **W37** Vague scale | Thousands love us · Teams worldwide · Millions reached · Trusted everywhere · Growing every day | Define what was counted and when, or leave it out. |
| **W38** Proof without context | Savings without costs · Growth without baseline · Uptime without period · Reviews without count · Speed without workload | Put the missing comparison next to the claim. |
| **W39** Synthetic activity | Random purchase toast · Resetting visitor count · Looping signups · Fake local customer · Fabricated queue length | Remove simulated demand. Show real availability only when useful. |
| **W40** Vague case studies | Challenge says complexity · Solution says innovation · Result says success · Quote repeats headline · No account of what changed | Describe the earlier workflow, intervention, measured change and remaining constraint. |

### Navigation, footers and calls to action

| Pattern | Five examples | Practical edit |
|---|---|---|
| **W41** Generic links | Learn more · Click here · Read more · Discover more · Go there | Name the destination when several links compete. “Compare storage limits.” |
| **W42** Unclear conversion | Get started · Join now · Let’s go · Take the leap · Make the switch | Name the first commitment. “Create a free account” or “Request a quote.” |
| **W43** Navigation sprawl | Solutions and offerings overlap · Company under resources · Multiple home links · One-item mega menu · Pricing buried under about | Group links by the visitor’s intent and test a real lookup. |
| **W44** Overlapping fixed controls | Announcement strip · Fixed navigation · Floating cart · Pinned chat bubble · Persistent cookie bar | Test the combined stack on a short screen. Keep the current task accessible. |
| **W45** Irrelevant production credits | Set in Inter · Typeset in Geist · Built with Tailwind · Designed in Figma · Deployed on Vercel | Cut production trivia from ordinary landing pages. Keep required credit or an intentional colophon. |
| **W46** Footer self-review | Crafted with care · Built with love · Made with coffee · Pixel perfect by design · Proudly handcrafted | Use the space for contact, support or genuinely relevant provenance. |
| **W47** Abandoned links | Empty social profile · Placeholder hash link · Old pricing PDF · Dead community invite · Careers link to homepage | Check each destination. Remove links that cannot fulfill their label. |
| **W48** Footer overload | Whole sitemap repeated twice · Giant brand wordmark over help · Newsletter after opt-out · Unused app store badges · Unscannable policy paragraph | Group destinations by purpose and keep common help routes obvious. |
| **W49** Contact dead ends | Contact opens nothing · Only an unattended bot · Phone hidden in an image · Map without address · Office hours without timezone | Give a working channel with the information needed to use it. |
| **W50** Navigation surprise | Logo exits signed-in app · External page replaces unsaved work · Language switch resets route · Back goes to homepage · Breadcrumb opens sibling page | Preserve context and signal consequential exits. |

[Back to index](#find-a-pattern)

## Product workflows

### Navigation and findability

| Pattern | Five examples | Practical edit |
|---|---|---|
| **P01** Mystery destinations | Hub · Center · Space · Studio · Console | Replace competing container names with tasks or objects people seek. |
| **P02** Hidden essentials | Search under settings · Billing behind avatar only · Save in overflow · Export under help · Back inside hamburger | Expose common actions where the work happens. |
| **P03** Vanishing location | No active tab · Collapsed parent section · Missing workspace name · Identical browser titles · Breadcrumb omits project | Keep the current object, scope and location identifiable. |
| **P04** Context amnesia | Back loses filters · Refresh resets tab · Detail closes to first page · Sort lost on edit · Return jumps to top | Restore the state people need to resume browsing. |
| **P05** Deep-link failures | Shared link opens dashboard · Copied URL misses selected record · Login loses destination · Refresh closes report · Bookmark opens default tenant | Give durable destinations stable addresses and restore authorized context. |
| **P06** Inconsistent routes | Settings moves by page · Same icon opens different tools · Two names for one view · Different back behavior per tab · Duplicated menus disagree | Choose one navigation model and reuse it. |
| **P07** Unstable menus | Hover tunnel · Four nested flyouts · Menu closes crossing gap · Submenu opens offscreen · Tiny disclosure target | Keep paths stable and support direct activation. |
| **P08** Tab misuse | Tabs behave like filters · Tabs unexpectedly submit · Hidden tabs lack overflow cue · Every tab opens new window · Tab switch discards edits | Separate view selection from actions and protect work in progress. |
| **P09** Workspace confusion | Identical project names · Account switch invisible · Company scope missing · Test and live look identical · Shared and private mixed | Show the active scope beside consequential actions. |
| **P10** Dead-end pages | No return to results · No reset after failed search · Expired invitation without recourse · Archived item without context · Missing page with logo only | Offer a useful route based on how the person arrived. |

### Controls and actions

| Pattern | Five examples | Practical edit |
|---|---|---|
| **P11** Generic buttons | OK on deletion · Submit on payment · Yes on publishing · Continue on irreversible transfer · Done on account closure | Name the outcome and object. “Delete 8 drafts.” |
| **P12** Equal-weight actions | Cancel and confirm both filled · Three bright submit buttons · Delete brighter than save · All toolbar items primary · Upgrade competes with finish | Emphasize the likely next step. Keep alternatives discoverable. |
| **P13** Unexplained disabled controls | Gray submit without reason · Locked feature without explanation · Unavailable date with no hint · Blocked export without permission route · Inactive save after edits | Explain the unmet condition close to the control. |
| **P14** Uncertain commitment | Toggle needs hidden save · Dropdown charges immediately · Preview sends a message · Selecting row starts job · Closing dialog applies changes | Separate choosing, previewing and committing where consequences differ. |
| **P15** Unsafe adjacency | Delete beside rename · Publish beside preview · Discard beside save · Remove all beside remove one · Send beside attach | Separate high-cost actions and offer recovery where possible. |
| **P16** Scope confusion | Delete row or record · Mute thread or account · Archive project or view · Apply to page or all results · Leave group or close panel | State the affected scope before commitment. |
| **P17** Mode mistakes | Edit looks like view · Live mode mimics preview · Selection mode hides count · Insert and replace look alike · Admin impersonation invisible | Identify the current mode and provide an obvious exit. |
| **P18** Toggle ambiguity | Left labeled On but thumb right · Double-negative switch · Color-only off state · Temporary switch looks permanent · Action verb reads like state | Use a positive setting name and show current state explicitly. |
| **P19** Invisible affordances | Swipe-only delete · Right-click-only edit · Long-press-only rename · Hover-only download · Drag-only sort | Offer a visible control for every essential action. |
| **P20** Unreliable targets | Only text inside button works · Checkbox label inert · Tiny arrow opens whole menu · Nested click fires parent · Overlay captures nearby taps | Match the active area to the visible object and isolate nested actions. |

### Forms and validation

| Pattern | Five examples | Practical edit |
|---|---|---|
| **P21** Label failures | Placeholder-only field · Example as field name · Unit instead of label · Label shared ambiguously · Floating label clipped on focus | Keep a persistent, specific label associated with each input. |
| **P22** Premature errors | Red on first keystroke · Invalid before interaction · Required warning on untouched page · Email rejected mid-address · Password fails while composing | Validate at a useful point and distinguish guidance from failure. |
| **P23** Unhelpful validation | Invalid input · Wrong format · Not allowed · Value rejected · Please correct errors | Explain the precise constraint beside the field and show an accepted example. |
| **P24** Late surprises | File limit after upload · Password rule after submit · Date restriction after selection · Required account at final step · Unsupported region after payment details | Reveal restrictions before people invest effort. |
| **P25** Hostile input masks | Spaces rejected in phone · Paste stripped incorrectly · Caret jumps to end · Leading zero dropped · Backspace stuck at punctuation | Accept common representations and preserve editing behavior. |
| **P26** Assumed identity | One-word name blocked · Surname required universally · ASCII-only names · Short names rejected · Forced honorific | Collect the minimum identity information the task genuinely requires. |
| **P27** Address rigidity | Mandatory state worldwide · Numeric postcode only · No apartment line · Fixed US phone prefix · Country change clears street | Adapt fields to location and preserve reusable entries. |
| **P28** Unnecessary labor | Type email twice · Re-enter known address · Manual date punctuation · Separate code boxes break paste · Required biography at signup | Reuse confirmed data, support paste and ask only for what matters now. |
| **P29** Lost submissions | Error clears form · Back wipes draft · Session expires silently · Upload resets other fields · Retry duplicates record | Preserve recoverable input appropriately and reconcile prior attempts. |
| **P30** Form navigation traps | Enter submits too early · Tab order crosses columns · Error above viewport · Focus stolen mid-entry · Next skips required step | Test completion and correction using only a keyboard. |

### Search, filters and selection

| Pattern | Five examples | Practical edit |
|---|---|---|
| **P31** Unclear search scope | Search says everything · Current folder implicit · Archived records excluded silently · Workspace changes silently · Hidden category filter | Name the search scope and expose active restrictions. |
| **P32** Weak search recovery | Strict punctuation match · Case-sensitive names without cue · No typo route · Zero results after extra space · Code search drops hyphens | Support plausible input variations while preserving exact lookup when needed. |
| **P33** Filter blindness | Active filters hidden in drawer · Badge count with no names · Defaults invisible · Date scope omitted · Cleared field leaves filter active | Summarize effective filters near results and let people remove them. |
| **P34** Apply confusion | Some filters instant · Others require apply · Close silently discards · Reset submits unexpectedly · Cancel keeps changes | Use one commitment model and distinguish pending edits. |
| **P35** Broken sorting | Arrow with no direction meaning · Numbers sorted as strings · New items shuffle ties · Only visible page sorted · Blank values dominate | Define order across the result set and keep ties stable. |
| **P36** Selection ambiguity | Select all means page · Hidden selected rows persist · Count ignores excluded items · Filter changes target set · Header checkbox misstates partial selection | State the number and scope before bulk actions. |
| **P37** Pagination friction | Next hidden at top · No last-page cue · Page resets on detail · Page size ignored · Infinite scroll hides footer | Support predictable movement and a reliable return position. |
| **P38** Result sameness | Identical titles · No path in filenames · People without organization · Orders without date · Devices without location | Include the smallest distinguishing detail for each result. |
| **P39** Autocomplete traps | First match forced · Stale suggestion wins · Enter commits wrong item · No free text despite valid input · Arrow keys scroll page | Keep typed text authoritative until the user explicitly chooses. |
| **P40** Export mismatch | Filters ignored · Hidden columns reappear · Only current page exported · Wrong timezone · Selected items ignored | Preview format, scope and count before creating the file. |

### Dialogs, onboarding and settings

| Pattern | Five examples | Practical edit |
|---|---|---|
| **P41** Modal abuse | Welcome interruption · One-line tooltip dialog · Nested confirmation · Full-screen newsletter · Popup explaining another popup | Keep supporting information in context. Interrupt for decisions that need attention. |
| **P42** Exit uncertainty | No close control · Escape loses work · Backdrop submits · Back exits app · X has different result from cancel | Offer predictable dismissal and explain unsaved consequences. |
| **P43** Empty confirmation | Are you sure? · Proceed? · Do it? · Confirm action? · Ready? | Name the affected object, consequence and available recovery. |
| **P44** Tour fatigue | Mandatory slideshow · Ten tooltips before use · Tour after every login · Tour blocks first task · Walkthrough for self-evident buttons | Teach the next unfamiliar step when it becomes relevant. |
| **P45** Premature permission | Notifications on entry · Location before map · Camera before scan · Contacts before invite · Microphone on homepage | Ask at the point of use and explain what the capability enables. |
| **P46** Blank onboarding | Empty dashboard with no path · New workspace without creation action · Template picker without previews · Checklist detached from tasks · Setup ends at settings | Guide people to one useful completed action. |
| **P47** Fake progress steps | Hidden extra stages · Optional step blocks finish · Progress resets on back · Steps change names · Done leads to another form | Show meaningful milestones and allow revision. |
| **P48** Scattered settings | Preferences under billing · Notifications in three menus · Account and team mixed · Defaults hidden under advanced · Identical options with conflicting state | Group settings by owner and show which value takes effect. |
| **P49** Bad defaults | Public sharing preselected · Every notification enabled · Most expensive tier selected · Destructive box prechecked · Global change assumed | Choose a reversible, low-surprise starting state and make scope explicit. |
| **P50** Save uncertainty | No dirty state · Saved badge before response · Two save buttons disagree · Unsaved work after tab change · Autosave failure invisible | Show pending, saved and failed states where people look for them. |

[Back to index](#find-a-pattern)

## System states and data

### Loading, progress and recovery

| Pattern | Five examples | Practical edit |
|---|---|---|
| **D01** Fake progress | Timer-driven percent · Stuck at 99% · Reaches 100% before work · Counter moves backward unexplained · Same ETA for every job | Report measured milestones. Use an indeterminate state when the total is unknown. |
| **D02** Uninformative waiting | Please wait · Working magic · Almost there · Hang tight · Doing our thing | Identify the operation and whether it can continue in the background. |
| **D03** Skeleton misuse | Placeholder unlike final layout · Shimmer forever · Skeleton over usable data · Entire page blanks on sort · Skeleton flashes for instant work | Keep existing content stable and indicate which region is updating. |
| **D04** Wrong empty state | Offline says zero items · Denied access says empty · Loading says no results · Failed query says no data · Filtered view says start creating | Distinguish absence, filtering, access, waiting and failure. |
| **D05** Silent background work | Import vanishes · Export has no destination · Queue has no status · Upload disappears on navigation · Retry runs invisibly | Give longer jobs a persistent location with outcome and next action. |
| **D06** Hollow retry | Retry repeats bad input · Retry offers no change · Retry disabled forever · Retry removes diagnostics · Retry creates second order | Explain what must change and ensure repetition is safe. |
| **D07** Concurrency blindness | Old save wins · Other editor overwritten · Two tabs diverge · Stale list replaces fresh record · Background refresh clears edits | Detect conflicts and let people compare or recover their work. |
| **D08** Offline confusion | Local edit marked synced · Queue hidden · Reconnection duplicates operations · Old snapshot looks live · Draft disappears on refresh | Differentiate local and shared state, including the last successful sync. |
| **D09** Weak cancellation | Cancel only hides progress · Stop leaves partial files unexplained · Canceled job sends result · Undo expires silently · Close aborts long upload | Explain what stops, what remains and how to resume. |
| **D10** Failure without boundaries | One widget takes down page · Single bad row aborts import silently · Failed image hides text · Timeout removes earlier results · Partial success labeled complete | Keep successful work available and identify the part that needs attention. |

### Feedback, errors and notifications

| Pattern | Five examples | Practical edit |
|---|---|---|
| **D11** Generic success | Success! · Done! · All set! · It worked! · Operation successful | Say what changed when the result is otherwise unclear. “Invoice saved as a draft.” |
| **D12** Generic failure | Oops! · Something went wrong · Unexpected issue · An error occurred · That didn’t work | Name the failed step, known impact and useful next action. |
| **D13** Blame language | You failed · You forgot · You entered it wrong · You broke something · Your mistake | Describe the problem in the input or system without assigning blame. |
| **D14** False certainty | Nothing was charged after timeout · All files safe before check · Everyone notified on enqueue · Issue resolved on retry · No changes after partial write | State only confirmed outcomes and provide a way to check unresolved ones. |
| **D15** Toast dependence | Only receipt in toast · Undo too brief · Error vanishes before reading · Copyable ID disappears · Toast hidden under keyboard | Keep important outcomes accessible after transient feedback disappears. |
| **D16** Notification duplication | Toast plus modal · Email plus SMS for routine save · Repeated identical alerts · Every row sends success · Push for currently viewed message | Combine related events and respect channel preferences. |
| **D17** Noise as urgency | Red dot for promotion · Warning for optional field · Critical label on maintenance note · Exclamation on routine update · Alarm for expected delay | Match prominence to the consequence and time available to respond. |
| **D18** Incomplete alerts | No affected account · No event time · No responsible party · No link to object · No next step | Include just enough context to decide whether and how to respond. |
| **D19** Misleading counters | Unread means total · Badge never clears · Old alerts counted twice · Hidden folder drives count · Dismissed item reappears | Make the count match what users can find and act on. |
| **D20** Support dead ends | Contact admin without identity · See logs without access · Try later indefinitely · Link to generic help homepage · Copy-disabled incident number | Offer a reachable route with a useful reference and relevant details. |

### Dashboards and metrics

| Pattern | Five examples | Practical edit |
|---|---|---|
| **D21** Irrelevant metrics | Total logins by default · Lifetime records on daily screen · Decorative uptime tile · Vanity profile views · Random growth panel | Start with the decision each metric supports. Remove idle totals. |
| **D22** Missing dimensions | Revenue without currency · Flow without time unit · Temperature without scale · Latency without unit · Power confused with energy | Print the quantity and unit where the number is read. |
| **D23** Ambiguous period | Today across zones · Month without year · Rolling week called this week · Year to date versus full year · Latest without timestamp | Expose the effective range, timezone and comparison period. |
| **D24** Delta ambiguity | Plus 8 with no base · Percent versus percentage points · Arrow without period · Relative change from zero · Forecast versus actual unlabeled | Show both values and define the comparison. |
| **D25** Polarity mistakes | Rising costs green · Falling defects red · Higher wait time celebrated · Lower churn warned · More alerts treated as success | Tie evaluation to a defined target. Leave ambiguous changes neutral. |
| **D26** False freshness | Live badge on batch data · Green dot after disconnect · Page load time as reading time · Paused feed appears active · Cached result marked current | Show source time and stale status separately from page refresh. |
| **D27** Missingness erased | Null shown as zero · No reading means normal · Pending treated as paid · Unknown category dropped · Incomplete day as full day | Distinguish unknown, unavailable, pending and measured zero. |
| **D28** False precision | Six decimals on estimates · Exact projected finish months away · Cent precision on rough budget · Long ratio in compact card · Highly precise confidence without basis | Round for the decision and explain the uncertainty that matters. |
| **D29** Broken aggregation | Average of unequal group averages · Sum of percentages · Duplicate records counted · Mixed currencies added · Total includes hidden categories | Define the population, units, weighting and inclusion rules. |
| **D30** Wall display failure | Tiny desktop controls on TV · Critical value below fold · Auto-rotation hides incident · No visible site name · Hover-only explanation on wallboard | Design for distance, passive viewing and persistent visibility of exceptions. |

### Charts and comparisons

| Pattern | Five examples | Practical edit |
|---|---|---|
| **D31** Misleading scale | Truncated magnitude bars · Unequal time intervals evenly spaced · Changing axes between peers · Unmarked log scale · Inverted axis without cue | Choose and label a scale that preserves the intended comparison. |
| **D32** Decorative charts | Sparkline from random data · Gauge without thresholds · Donut for one number · Radar chart for unrelated units · 3D pie with perspective | Use a direct value or a simpler comparison when shape adds nothing. |
| **D33** Legend scavenger hunt | Remote legend · Identical swatches · Series order differs · Legend wraps ambiguously · Names available only on hover | Label series near the data or match the visible ordering. |
| **D34** Crowded axes | Overlapping dates · Vertical category names · Every tick labeled · Decimals cut off · Units repeated until unreadable | Reduce tick density and choose an orientation that fits the labels. |
| **D35** Invisible uncertainty | Forecast drawn as history · Missing periods joined · Small sample hidden · Range collapsed to midpoint · Model output labeled observation | Mark estimates, gaps, sample limits and relevant ranges. |
| **D36** Chart junk | Thick grid dominates · Drop shadows distort bars · Neon glow on lines · Icons replace equal units · Background image obscures marks | Keep the data more prominent than the scaffolding. |
| **D37** Poor chart choice | Pie for negative values · Stack for precise interior comparison · Line through unordered names · Map for unrelated categories · Gauge for a long trend | Choose the chart from the question people need to answer. |
| **D38** Inconsistent encodings | Same color means different sites · Category order jumps · Bar width changes by accident · Different denominators share axis · Actual and target indistinguishable | Keep mappings stable across the comparison. |
| **D39** Annotation clutter | Callout on every value · Labels collide · Arrows obscure peaks · Floating percentage without target · Narrative repeats every point | Annotate the exception or inference readers might miss. |
| **D40** Inaccessible detail | Tooltip-only values · No text summary · Color-only categories · Chart image too small to inspect · No route to exact figures | Provide a readable takeaway and access to underlying values when needed. |

### Tables, records and exports

| Pattern | Five examples | Practical edit |
|---|---|---|
| **D41** Records forced into cards | One invoice per giant tile · Rows split into mini cards · Repeated label per cell on desktop · Fixed-height cards hide notes · One column per carousel slide | Use aligned rows for scanning and comparing repeated fields. |
| **D42** Lost headers | Headers scroll away · Units in distant title · Group heading disappears · Frozen column covers labels · Printed continuation lacks header | Keep row and column identities available where values are read. |
| **D43** Numeric disorder | Amounts centered · Mixed precision by accident · Minus signs clipped · Dates mixed with free text · Thousands separators inconsistent | Align comparable data and standardize its display. |
| **D44** Truncation harm | Identifiers differ only at end · Names all show same prefix · Error text clipped · Filename extension missing · Address cut before city | Preserve distinguishing characters and offer full text plus copy. |
| **D45** Action overload | Five icons per row · Delete always loud · Same menu repeated in every cell · Edit on hover only · Row click fights text selection | Expose frequent actions and group the remainder predictably. |
| **D46** Density failure | Huge padding on logs · Rows too tight to target · Avatars dominate numeric data · Repeated empty columns · Excessive zebra contrast | Fit density to reading distance, interaction and comparison needs. |
| **D47** Hidden provenance | Manual override unmarked · Calculated value looks entered · Merged sources anonymous · Imported row lacks batch · Correction indistinguishable from original | Expose origin and revision when they change interpretation. |
| **D48** Status ambiguity | Active contract or device · Closed paid or canceled · Pending with no owner · Complete but unsent · Failed without stage | Name the actual lifecycle state and the party who acts next. |
| **D49** Broken output | Leading zeros lost · Dates reinterpreted · Decimals changed by locale · Unicode names corrupted · Formulas exported as stale values | Open the result in its intended reader and compare representative records. |
| **D50** Print-hostile views | Controls printed · Columns cut off · Dark page drains ink · Blank page after table · Filter summary omitted | Create a readable print layout that preserves scope and relevant labels. |

[Back to index](#find-a-pattern)

## Devices, access and motion

### Mobile and responsive layouts

| Pattern | Five examples | Practical edit |
|---|---|---|
| **A01** Desktop shrinkage | Tiny sidebar on phone · Five fixed columns · Scaled-down desktop text · Offscreen dialog controls · Horizontal page drift | Recompose the task around available width. Keep necessary table scrolling local. |
| **A02** Breakpoint cliffs | Tablet loses navigation · Medium width overlaps logo · Landscape hides submit · Dual menu at threshold · Sudden empty column | Resize continuously between target widths and check intermediate states. |
| **A03** Obstructed screens | Keyboard covers input · Bottom bar masks total · Cutout hides close · Floating help covers send · Sticky header covers anchor | Reserve actual occupied space and keep focused content visible. |
| **A04** Touch crowding | Adjacent small checkboxes · Close beside star · Tiny calendar arrows · Pagination digits touching · Inline icons jammed together | Enlarge active areas and separate competing actions. |
| **A05** Gesture conflicts | Swipe fights browser back · Vertical drag traps scroll · Carousel captures diagonal movement · Pull refresh loses edits · Pinch reserved for decorative effect | Preserve familiar platform gestures and offer a control alternative. |
| **A06** Bad mobile keyboards | Phone pad for alphanumeric code · No decimal key · Autocorrect changes username · Capitalization changes identifier · Next closes keyboard | Match input behavior to the allowed data and test actual entry. |
| **A07** Layout instability | Late image pushes button · Banner appears under finger · Font swap moves link · Results reorder during tap · Ad insertion shifts checkout | Reserve space and defer disruptive changes during interaction. |
| **A08** Orientation loss | Rotation clears form · Video exits on rotate · Landscape clips menu · Portrait-only reading view · Split view loses selection | Preserve state across resizing, rotation and window changes. |
| **A09** Mobile feature gaps | No export · No filter reset · No account closure · Missing file preview · No way to inspect full value | Provide a workable equivalent for essential desktop tasks. |
| **A10** Large-screen neglect | Stretched paragraphs · Controls at opposite extremes · Dialog wider than its content · Tiny centered canvas · Unused space beside cramped table | Constrain reading width and give work surfaces the extra space. |

### Keyboard and focus

| Pattern | Five examples | Practical edit |
|---|---|---|
| **A11** Invisible focus | Outline removed · Focus matches hover · Ring behind overlay · Focus lost on dark background · Indicator clipped by container | Keep keyboard position unmistakable on every surface. |
| **A12** Unnatural traversal | Footer before main content · Hidden drawer receives focus · Tab jumps across unrelated panels · Reverse order broken · Decorative icons create stops | Follow the visible task sequence and skip inactive material. |
| **A13** Focus traps | Cannot leave embedded editor · Modal has no keyboard exit · Menu loops forever · Calendar captures Tab · Video player traps controls | Provide predictable exits and confine focus only while genuinely modal. |
| **A14** Focus loss | Dialog closes to page top · Deleted row leaves no focus · Refresh resets position · Route change leaves focus in old menu · Validation jumps to unrelated field | Move focus to a logical surviving control or new task heading. |
| **A15** Mouse dependence | Clickable text lacks keyboard behavior · Hover menu cannot open · Drag required to upload · Canvas hotspots only · Right click required for options | Provide operable controls through ordinary keyboard navigation. |
| **A16** Shortcut hazards | Single key deletes while typing · Browser shortcut hijacked · No shortcut discovery · Global Enter sends from notes · Escape clears entire form | Scope shortcuts to the current context and guard costly actions. |
| **A17** Skip friction | Repeated navigation before every page · Huge toolbars before editor · No way past long filters · Every grid cell a separate stop · Chat history before composer | Offer direct routes to major work areas and suitable grouped navigation. |
| **A18** Hidden on focus | Tooltip covers next control · Sticky element obscures target · Scrolled panel misses target · Focused item outside clipped list · Zoom hides active button | Scroll the active element fully into view and check at enlarged scale. |
| **A19** Unexpected activation | Focus submits · Arrow selection navigates away · Tab opens popup · Selecting suggestion sends form · Space scrolls instead of activating | Separate exploration from commitment. |
| **A20** Custom widget drift | Checkbox behaves like button · Tabs ignore arrow navigation · Slider cannot be adjusted · Dropdown cannot be dismissed · Radio group allows many choices | Prefer native controls and preserve familiar interaction conventions. |

### Readable and assistive interfaces

| Pattern | Five examples | Practical edit |
|---|---|---|
| **A21** Unnamed controls | Unlabeled search glyph · Five identical Edit links · Blank upload button · Unnamed chart toolbar · Voice command mismatches visible label | Give each action a clear accessible name with the relevant object. |
| **A22** Broken structure | Heading made from bold text · Heading levels chosen for size · List simulated with punctuation · Table built from spaces · Landmarks indistinguishable | Encode the reading structure in the document or interface. |
| **A23** Alt text noise | Image of image · Filename as description · Logo repeated four times · Decorative flourish narrated · Caption repeated word for word | Describe the image’s function or unique information. Skip purely decorative narration. |
| **A24** Missing nonvisual meaning | Chart says graph · Icon-only warning · Image-only instructions · Map without written location · Screenshot of an error without text | Provide the equivalent information in readable text. |
| **A25** Color dependence | Required means red · Open slots shown only in green · Heatmap without values · Selected border changes hue only · Wrong answer shown only by tint | Add words, marks or patterns conveying the distinction. |
| **A26** Unreadable zoom | Text clipped in fixed box · Buttons overlap at larger type · Pinch zoom blocked · Labels vanish on enlargement · Popup cannot scroll | Test enlarged text and constrained viewports together. |
| **A27** Silent changes | Error inserted offscreen · Search count updates silently · Upload completes without notice · Saved status invisible to assistive tools · New message has no cue | Make consequential changes perceivable without moving focus unnecessarily. |
| **A28** Excessive announcements | Entire page reread on sort · Timer announced each second · Repeated loading alerts · Every typed character echoed twice · Background feed interrupts form | Announce meaningful changes once at an appropriate urgency. |
| **A29** Media exclusions | Speech without captions · Audio-only instructions · Unlabeled speaker changes · Silent visual demo with no description · Transcript misses critical numbers | Offer an equivalent route to the spoken and visual information. |
| **A30** Pointer precision demands | Tiny resize grip · Path drawing required · Tooltip vanishes crossing gap · Timed double-click only · Hold gesture with no alternative | Allow forgiving targets and simpler ways to complete the same task. |

### Motion and performance

| Pattern | Five examples | Practical edit |
|---|---|---|
| **A31** Scroll hijacking | Wheel advances slide · Forced section snapping · Horizontal story on vertical scroll · Pinned text blocks progress · Back-scroll reverses animation slowly | Return control of reading speed and position to the reader. |
| **A32** Delayed reveals | Text starts invisible · Each word fades separately · Cards wait in sequence · Critical button animates last · Repeated reveal on scroll back | Make meaningful content available immediately. |
| **A33** Pointless motion | Bobbing icons · Looping gradient · Pulsing status at rest · Orbiting logos · Constant marquee | Reserve motion for changes that benefit from attention. |
| **A34** Pointer gimmicks | Custom cursor hides precision · Magnetic button escapes · Tilt on dense cards · Trailing particles · Spotlight reveals essential copy | Keep pointer behavior stable and essential information continuously visible. |
| **A35** Slow feedback | Decorative pause before submit · Button morph delays confirmation · Page transition blocks typing · Success animation traps user · Artificial splash timer | Acknowledge input immediately and let work continue. |
| **A36** Disorienting movement | Full-screen zoom · Strong parallax · Spinning background · Abrupt lateral route change · Large spring bounce | Reduce displacement and provide a calmer experience when requested. |
| **A37** Autoplay interference | Audio on arrival · Carousel moves mid-read · Video steals focus · Repeated loop with no pause · Slide resets after interaction | Let readers start, pause and revisit time-based content. |
| **A38** Animated numbers | Revenue counts from zero · Dashboard restarts on every tab · Price rolls slowly · Random digits scramble · Numbers animate during comparison | Display the actual value immediately and keep comparisons stable. |
| **A39** Wasteful decoration | Huge background video · Several unused typefaces · Full-size images for icons · Animation engine for one fade · Offscreen effects running continuously | Remove expensive elements that do little for the task and test on slower devices. |
| **A40** Fragile baseline | Page blank if animation fails · Text loaded through canvas only · Menu unavailable until video loads · Decorative widget blocks checkout · Failed font hides icons | Keep core reading and actions usable when optional assets fail. |

### Language, formats and localization

| Pattern | Five examples | Practical edit |
|---|---|---|
| **A41** Translation debris | Raw translation key · Mixed-language buttons · Untranslated errors · English-only date picker · Fallback copy inside a sentence | Review complete workflows in the selected language, including errors and exports. |
| **A42** String assembly | Verb plus arbitrary noun · Fixed English word order · Colon stitched to translated label · Possessive built from username · Plural suffix appended in code | Translate whole messages with named values and grammatical context. |
| **A43** Plural errors | 1 items · 0 result · 2 person · 1 days left · 1 files selected | Use the language’s plural forms and test zero, one and larger counts. |
| **A44** Date ambiguity | 03/04/05 · Tomorrow in an old email · Friday without date · Midnight without boundary · Quarter without fiscal calendar | Use a locally clear date and give exact boundaries where they affect decisions. |
| **A45** Timezone errors | Server time presented as local · Meeting without zone · Wrong daylight offset · Export differs from screen · Scheduled task shifts silently | Show the relevant zone and preview scheduled times in context. |
| **A46** Currency confusion | Dollar sign across currencies · Price without billing period · Mixed currency totals · Tax status hidden · Conversion without effective date | State currency, time basis and any consequential adjustments. |
| **A47** Locale damage | Turkish dotted İ mishandled · Decimal comma rejected · Surname accents stripped · Local month names sorted alphabetically · Address order forced into English | Use locale-aware formatting, comparison and text processing. |
| **A48** Direction errors | Back arrow points forward · Arabic text aligned inconsistently · Mixed-direction code reordered · Input caret jumps around digits · Mirrored brand mark | Check right-to-left layouts and isolate identifiers that retain their direction. |
| **A49** Expansion failure | German action truncated · Turkish tab wraps over icon · Long month clips date · Translated tooltip exceeds screen · Larger script loses descenders | Use flexible dimensions and test real translations with long and tall glyphs. |
| **A50** Cultural assumptions | One weekend pattern · One measurement system · Flag used for language · One calendar assumed · Local idiom translated literally | Ask for or infer relevant preferences carefully and provide a way to change them. |

[Back to index](#find-a-pattern)

## Copywriting and voice

### Empty marketing language

| Pattern | Five examples | Practical edit |
|---|---|---|
| **C01** Revolution vocabulary | Revolutionize · Redefine · Transform · Disrupt · Reinvent | Say what changes in the reader’s day. “Approve expenses from your phone.” |
| **C02** Innovation filler | Cutting-edge · Next-gen · State-of-the-art · Groundbreaking · Future-ready | Name a capability a reader can evaluate. |
| **C03** Abstract benefit | Unlock potential · Drive impact · Elevate performance · Empower growth · Maximize value | Identify the result and who gets it. “Dispatchers can see which vans are available.” |
| **C04** Effort claims | Seamlessly · Effortlessly · Frictionlessly · In a breeze · Without lifting a finger | Describe the remaining steps. “Import a CSV and choose the date column.” |
| **C05** Empty breadth | All-in-one · End-to-end · One-stop shop · Everything you need · Complete ecosystem | Name what is included and the boundary that matters. |
| **C06** Vague intelligence | Smart insights · Intelligent automation · AI-powered excellence · Cognitive engine · Predictive magic | Specify the input, output and role of human review. |
| **C07** Vague speed claims | Blazing fast · Lightning quick · At speed · Instantaneous · Supercharged | Give a measured time under stated conditions or describe the step eliminated. |
| **C08** Scale clichés | Built to scale · Grow without limits · Any size · Enterprise-grade · Infinitely scalable | State a tested limit, supported workload or relevant deployment option. |
| **C09** Quality by assertion | Premium experience · Unmatched quality · Best-in-class · Exceptional excellence · Superior solution | Provide an observable quality such as a repair term or material specification. |
| **C10** Empty customer promises | People first · Obsessed with you · Built around you · Your success is ours · We care deeply | Describe a concrete commitment the organization can meet. |

### Formulaic sentence structures

| Pattern | Five examples | Practical edit |
|---|---|---|
| **C11** Manufactured contrast | More than a tool · It’s not about X, it’s about Y · Beyond a platform · Not just X but Y · Forget X, meet Y | Make the positive claim directly unless the distinction corrects a real misconception. |
| **C12** Forced triplet | Fast. Simple. Smart. · Plan. Build. Win. · Less noise. More focus. Better results. · Connect. Create. Conquer. · Dream. Do. Deliver. | Use the actual sequence or one strong sentence. |
| **C13** False spectrum | From ideas to impact · From chaos to clarity · From good to great · From vision to reality · From zero to hero | Name a meaningful starting point and deliverable. |
| **C14** Rhetorical warmup | Ever wondered why? · What if you could? · Imagine a world where · Tired of the hassle? · Sound familiar? | Start with the fact or problem unless the question invites a real choice. |
| **C15** Canned opening | In today’s fast-paced world · In an era of change · As technology evolves · In a rapidly shifting landscape · Now more than ever | Delete the opening and check whether the sentence improves. |
| **C16** Artificial suspense | Here’s the thing · The secret? · The best part? · But there’s a catch · What happened next? | Lead with the finding in task-oriented writing. |
| **C17** Compulsory crescendo | And that’s just the beginning · The possibilities are endless · The future awaits · This changes everything · The sky’s the limit | End on a result, choice or relevant next step. |
| **C18** Reassurance loop | We’ve got you covered · Rest assured · You’re in good hands · No need to worry · Leave the rest to us | Give the concrete protection or outcome people need to know. |
| **C19** Generic inclusivity | Whether you’re a beginner or a pro · Big or small · No matter who you are · For every kind of team · Whatever your journey | List real eligibility, support or prerequisites. |
| **C20** Catchphrase symmetry | Your data, your way · One team, one dream · Big ideas, small effort · Less work, more wow · Real people, real results | Trade rhythm for information when the line must explain a product. |

### Inflated business and technical prose

| Pattern | Five examples | Practical edit |
|---|---|---|
| **C21** Noun piles | Customer engagement optimization platform · Workflow enablement solution · Operational excellence framework · Value realization journey · Business process transformation strategy | Recover the verb and object. “Route customer requests to the right team.” |
| **C22** Verb inflation | Utilize · Leverage · Facilitate · Operationalize · Actualize | Choose the exact action. Use, send, schedule, approve and publish describe different work. |
| **C23** Office clichés | Circle back · Touch base · Move the needle · Align on synergies · Take this offline | Name the person, action and intended outcome. |
| **C24** Empty connectors | It is worth noting that · It should be mentioned that · As previously stated · Needless to say · It goes without saying | Start at the first word that carries information. |
| **C25** Long substitutions | In order to · Due to the fact that · At this point in time · In the event that · On a daily basis | Try “to,” “because,” “now,” “if” and “daily.” |
| **C26** Hidden actor | It was decided · Mistakes were made · Approval is required · Concerns were raised · Action will be taken | Name the responsible party when ownership matters. |
| **C27** Ambiguous reference | Handle this · Update it · Use the above · Refer to the former · They will review | Repeat the object or role when more than one is plausible. |
| **C28** Jargon without payoff | Orchestration layer · Unified fabric · Composable stack · Single pane of glass · Digital nervous system | Explain the operation first. Keep established terms that the audience uses precisely. |
| **C29** Meaningless modifiers | Really unique · Extremely robust · Highly advanced · Truly exceptional · Incredibly powerful | Remove the intensifier. Replace unsupported judgments with observable facts. |
| **C30** Redundant doubles | Future plans · Added bonus · Final outcome · Past history · End result | Keep the shorter form unless the distinction carries meaning in context. |

### Tone and human behavior

| Pattern | Five examples | Practical edit |
|---|---|---|
| **C31** Overfamiliar system | Hey bestie · You crushed it · Look at you go · Welcome back, legend · Nice one, superstar | Match the relationship. A routine save rarely needs applause. |
| **C32** Childish failure | Oopsie daisy · Our bad, buddy · The gremlins struck · Houston, we have a problem · The internet had a moment | Use a calm explanation proportional to the loss or delay. |
| **C33** False empathy | We know exactly how you feel · We feel your pain · We understand your frustration · We’re heartbroken too · We’re just as upset | Acknowledge the concrete impact and describe the response. |
| **C34** Apology spiral | So very sorry · Deepest apologies · Please accept our sincere regret · Sorry again for this · We cannot apologize enough | Own the mistake once and explain the remedy. |
| **C35** Forced excitement | Exciting news! · Drumroll please · Ta-da! · Woohoo! · Big things are happening! | Put the news first. Save celebration for an occasion that matters to the reader. |
| **C36** Condescension | Simply configure DNS · Obviously · As everyone knows · Even you can · Just run the migration | Remove judgments about difficulty. Supply prerequisites or a first step. |
| **C37** Assumed emotion | You’ll love this · We know you’re excited · You must be wondering · You’re going to be amazed · You probably hate paperwork | Describe the experience and let the reader judge it. |
| **C38** Guilt as engagement | We miss you · Don’t leave us · You’re breaking our hearts · Your streak is crying · Everyone is waiting for you | Offer a truthful reason to return and a clear way to opt out. |
| **C39** Personality collision | Playful overdue notice · Sarcastic access denial · Joke after data loss · Confetti on account closure · Flirty workplace reminder | Check tone against the reader’s likely situation and the stakes. |
| **C40** Unwanted theatrics | Emoji after every line · Multiple exclamation marks · Shouted commands · Repeated ellipses for suspense · Random words in quotes | Let wording carry the tone. Use punctuation for its reading function. |

### Instructions, labels and microcopy

| Pattern | Five examples | Practical edit |
|---|---|---|
| **C41** Tautological help | Enter your name in Name · Select an option to select · Click Save to save · Search to find things · Use filters to filter | Remove the hint or explain a constraint, consequence or example. |
| **C42** Pointless subtitles | Settings for your settings · Manage your management tools · Your dashboard at a glance · Overview of the overview · A list of your items | Use the space for scope, a relevant limit or nothing. |
| **C43** Directional dependency | Click the green button · See the box on the right · Tap below · Refer to the icon above · Choose the third option | Name the control or destination so the instruction survives layout changes. |
| **C44** Ambiguous time | Shortly · Soon · In a bit · At the earliest · Momentarily | Give a supported estimate, deadline or way to check progress. |
| **C45** Vague objects | Manage stuff · Update details · Process item · Handle request · Run operation | Use the domain noun and verb. “Approve timesheet.” |
| **C46** Terminology drift | Client and customer · Team and workspace · Job and task · Remove and delete · Send and publish | Use one term per concept and explain genuinely different outcomes. |
| **C47** Negative knots | Don’t disable alerts · Uncheck to avoid opting out · Prevent hiding inactive rows · No unpaid items excluded · Disable do not disturb | Write the desired state positively and test both settings. |
| **C48** Unclear optionality | If applicable without criteria · Required fields not marked · Optional field blocks submission · Recommended sounds compulsory · Skip link says later but never returns | Identify required steps, applicable conditions and the consequence of skipping. |
| **C49** Format guessing | Date expects unknown order · Amount expects cents · Username silently lowercased · List expects semicolons · Time expects UTC | Show the accepted format before entry and accept reasonable alternatives. |
| **C50** Misleading brevity | Free with required purchase · Unlimited with hidden cap · Now for a scheduled job · Private with team access · Saved for local draft only | Keep the qualifier that changes what a reasonable reader would expect. |

[Back to index](#find-a-pattern)

## Audience boundaries and documents

### Assistant and production residue

| Pattern | Five examples | Practical edit |
|---|---|---|
| **T01** Chat wrapper | Here’s the revised version · Sure, I can help · As requested, I have · Below is your document · Absolutely, here you go | Begin with the deliverable’s own title or first sentence. |
| **T02** Closing chatter | Let me know if you need changes · Hope this helps · Want me to expand this? · I can also make a PDF · Happy to refine further | End at the reader’s natural stopping point. Put handoff offers in the covering message. |
| **T03** Prompt echoes | Keep it concise · Use a professional tone · No generic AI language · Mention the following points · Make it look premium | Apply the instruction and remove the instruction itself. |
| **T04** Process narration | I searched the web · I reviewed your attachment · I shortened this paragraph · I chose a cleaner layout · I kept your original voice | Keep methods only where readers need them to assess the work. |
| **T05** Irrelevant tool limitations | I couldn’t browse · The PDF parser failed · I don’t have access to your drive · My context is limited · The image tool timed out | Resolve the gap before release or tell the owner privately. Disclose material limitations in reader terms. |
| **T06** Design self-description | This elegant interface · Our intuitive layout · Clean modern typography · A visually appealing dashboard · This section uses generous spacing | Delete the self-review. Make the work demonstrate those qualities. |
| **T07** Implementation chatter | This button triggers an API · Rendered with React · Stored in a JSON object · Using CSS grid here · Placeholder until backend is ready | Explain the user-visible effect. Put implementation detail in technical documentation if needed. |
| **T08** Editorial stage directions | Insert logo here · Add quote from CEO · Designer to crop image · Replace with final chart · Move this to page two | Finish the edit, remove the unfinished component or hold it for review. |
| **T09** Revision residue | Updated per feedback · Version with stronger hook · Removed repetitive claims · Option B preferred · Final clean copy below | Keep change history in the review record unless revision tracking serves the recipient. |
| **T10** Internal strategy notes | Sales wants this highlighted · Client may push back · Avoid mentioning delays · Legal hasn’t seen this yet · This makes us look better | Route internal discussion to reviewers. Resolve approval and substantive disclosure issues before publication. |

### Uncertainty, evidence and disclosure

| Pattern | Five examples | Practical edit |
|---|---|---|
| **T11** Free-floating doubt | I’m not sure · This is not verified · I may be wrong · Probably accurate · Take this with a grain of salt | Remove irrelevant self-commentary. For material doubt, identify the exact claim, uncertainty and consequence. |
| **T12** Blanket caveats | Figures may vary · No guarantees · Use at your own risk · Information may be incomplete · Everything is subject to change | State the specific dependency or limitation. Preserve applicable required wording. |
| **T13** Invented confidence | Definitely resolved · Guaranteed accurate · Fully verified · Completely risk-free · 100% reliable | Limit the claim to what the check established. “All 12 sample exports opened.” |
| **T14** Confidence leakage | Confidence 0.83 · Likely true per model · Low hallucination risk · Self-check passed · High certainty response | Keep internal ratings out of ordinary copy. Explain meaningful, interpretable uncertainty where it informs a choice. |
| **T15** Buried limitation | Pilot result in fine print · Estimate label only in appendix · Unavailable regions behind tooltip · Unconfirmed date in footer · Exclusions after signature | Place the qualification next to the statement or action it changes. |
| **T16** Vague sourcing | Experts agree · Studies show · Research suggests · According to reports · It is widely known | Identify the relevant evidence and its scope, or remove the borrowed authority. |
| **T17** Evidence mismatch | Survey presented as usage · Forecast presented as sale · Receipt presented as approval · Internal test presented as certification · Correlation presented as cause | Write the strongest conclusion the evidence actually supports. |
| **T18** Missing boundary | Test without environment · Estimate without assumptions · Quote without validity period · Result without excluded cases · Comparison without sample size | Add the minimum context needed to interpret and use the result. |
| **T19** Hedging pileup | Might possibly · Could potentially · Seems perhaps · May or may not · It appears likely that it could | Use one calibrated qualifier and specify what would resolve the uncertainty. |
| **T20** False completeness | All issues fixed after spot check · Every device online with missing sensors · No complaints from an empty inbox · No defects without testing · Complete list from one source | Scope the statement to the observed population and make material gaps visible. |

### Placeholders, metadata and private context

| Pattern | Five examples | Practical edit |
|---|---|---|
| **T21** Template leftovers | Lorem ipsum · Company Name Here · John Doe in real contract · TBD in published headline · Sample testimonial in production | Replace with approved content or remove the element. Keep deliberate blanks in reusable templates. |
| **T22** Unresolved fields | {{first_name}} · [INSERT DATE] · %PRODUCT_NAME% · undefined · [object Object] | Render missing-value cases and provide a meaningful fallback or block release. |
| **T23** Internal identifiers | Build hash in headline · Database key as customer name · Ticket slug as document title · Experiment bucket in banner · Component ID in navigation | Use reader-recognizable labels. Keep reference numbers when they help support or traceability. |
| **T24** Path leakage | Local home directory · Private share path · Temporary export location · Build machine filename · Internal asset URL | Use recipient-accessible links and descriptive filenames. |
| **T25** Citation residue | Unresolved footnote number · Internal retrieval token · Broken reference field · Bare search-result ID · Citation needed marker | Resolve each reference to a usable source or revise the unsupported claim. |
| **T26** Hidden review material | Tracked deletions · Margin comments · Speaker notes · Hidden spreadsheet tabs · Off-slide text | Inspect the recipient’s actual copy, including editable and hidden content. |
| **T27** Metadata surprises | Author from old template · Previous client in title · Internal subject line · Device location in photo · Confidential project keywords | Review file properties and embedded asset metadata against the intended audience. |
| **T28** Screenshot spills | Unrelated browser tabs · Private bookmarks · Personal notifications · Other customer names · Account email in corner | Capture a clean, representative view and inspect the full image before sharing. |
| **T29** Debug residue | Stack trace on public page · Raw response body · Internal service name · Test console overlay · Feature flag label | Show a task-level explanation and a useful reference. Keep diagnostics in an appropriate support channel. |
| **T30** Wrong audience | Procurement note in customer quote · Reviewer instructions in report · Support escalation script on help page · Writer brief in press release · Internal margin on proposal | Separate deliverables by recipient and check each version independently. |

### Reports, proposals and manuals

| Pattern | Five examples | Practical edit |
|---|---|---|
| **T31** Excessive front matter | Giant title on short memo · Stock cover before urgent answer · Second title page · Three logos before subject · Empty divider before summary | Start with the subject and result when speed of use matters. |
| **T32** Hollow executive summary | This report examines · Several findings emerged · The results are interesting · Recommendations follow · Further details are below | Lead with the finding, consequence and decision required. |
| **T33** Structure inflation | Contents page for one page · Heading over one obvious sentence · Section called Main Content · Nested numbering for two points · Conclusion repeats introduction | Use headings that let a reader find or understand something faster. |
| **T34** Buried decision | Approval request on last page · Price only in appendix · Deadline only in email · Blocking issue under background · Recommendation hidden in chart caption | Put the decision and its constraints together near the beginning. |
| **T35** Proposal padding | Company history before scope · Mission statement before price · Generic methodology copied across bids · Unrelated service catalog · Awards crowd out deliverables | Lead with scope, deliverables, timing, price and relevant exclusions. |
| **T36** Unusable procedure | Prerequisite after first command · Missing starting location · Multiple branches in one step · No expected result · No failure route | Give a starting state, actions, checks and recovery for likely failures. |
| **T37** Instruction drift | Old menu names · Screenshots from another release · Steps for wrong role · Button renamed mid-guide · Procedure assumes a different device | Walk through the procedure as the intended reader in the relevant version. |
| **T38** Vague accountability | Owner listed as team · Deadline says ASAP · Decision marked discussed · Action says follow up · Open issue has no next review | Record the responsible role, deliverable and date or trigger. |
| **T39** Broken references | See above after reflow · Wrong figure number · Missing attachment · Table of contents points to old page · Link requires author’s access | Verify references in the distributed version from the recipient’s perspective. |
| **T40** Language of ceremony | We are pleased to present · Please be informed that · Kindly be advised · For your esteemed consideration · We hereby wish to communicate | Open with the matter at hand unless a formal convention has a specific purpose. |

### PDFs, slides and exported documents

| Pattern | Five examples | Practical edit |
|---|---|---|
| **T41** Page-break damage | Heading stranded at bottom · Single bullet on next page · Split signature block · Figure separated from caption · Table total alone | Keep related items together and review the final page sequence. |
| **T42** Footer pollution | Generator watermark from trial · Raw export timestamp · Full local file path · Theme name · Draft watermark on approved release | Keep only meaningful identification, page navigation, required notices and accurate status. |
| **T43** Header repetition | Full cover on every page · Huge logo on each slide · Repeated executive summary · Full contact block above every table · Document title printed three times | Use a short running identifier where pages may circulate separately. |
| **T44** Template mismatch | Old company name in master · Previous year on title slide · Other client in appendix · Wrong logo variant · Mixed paper sizes by accident | Inspect master layouts, inherited elements and the entire exported file. |
| **T45** Overloaded slides | Paragraphs read aloud · Six unrelated charts · Clip-art per bullet · Tiny data table from spreadsheet · Every word animated | Give the slide one communication job. Put reference detail where it can be read. |
| **T46** Vague slide titles | Overview · Results · Update · Analysis · Key takeaways | For a finding, write what happened. “Returns fell after the packaging change.” |
| **T47** Decorative status reports | Traffic lights with no criteria · Progress rings without scope · Roadmap without dates · Heatmap without definition · Checkmarks without evidence | Define the status and what action follows from it. |
| **T48** Unreadable exports | Rasterized body text · Missing glyphs · Links flattened · Copy order scrambled · Text clipped at margins | Open the exported artifact. Search, select, copy and inspect representative pages. |
| **T49** Poor handoff names | final_final_v7 · Untitled document · Copy of proposal · Export 184629 · New presentation 2 | Use subject, relevant date and meaningful revision or status where needed. |
| **T50** Presentation residue | Click to add title · Presenter cue on slide · Animation-dependent PDF · Hidden backup slide in public deck · Unresolved rehearsal note | Review each delivery format on its own, including the static version. |

[Back to index](#find-a-pattern)

## Trust, commerce and communication

### Pricing, checkout and subscriptions

| Pattern | Five examples | Practical edit |
|---|---|---|
| **R01** Obscured price | Per-month price billed yearly · Per-seat unit hidden · Starting price with no qualifying plan · Mandatory setup omitted · Renewal jumps in fine print | Show the actual commitment, amount due now and renewal terms at the choice. |
| **R02** Unhelpful plan comparisons | Every row a checkmark · Different units across plans · Missing usage limits · Vague premium support · Features renamed across tiers | Use consistent rows with actual limits and meaningful differences. |
| **R03** Recommendation games | Most popular without evidence · Best value for everyone · Plan preselected by margin · Oversized expensive tier · Tiny free-tier link | Explain who benefits from a plan and make alternatives easy to compare. |
| **R04** Trial traps | Card required late · Automatic charge unclear · End date missing · Trial shorter than headline implies · Cancellation path concealed | State when access changes, what it costs and how to stop it. |
| **R05** Checkout surprises | Fee added on final click · Shipping hidden until after signup · Donation added silently · Extra warranty preselected · Currency switches at payment | Keep an itemized total visible and require deliberate choices for extras. |
| **R06** Quantity mistakes | Plus adds a pack · Minimum appears at checkout · Quantity resets on refresh · Remove clears entire cart · Zero quantity treated as one | Show the unit, per-item price and updated total with an easy correction. |
| **R07** Payment uncertainty | Double-tap submits twice · Spinner with no receipt route · Decline clears cart · Pending labeled failed · Retry offered before status check | Preserve the order and provide a reliable way to check payment state. |
| **R08** Cancellation obstruction | Online signup but phone-only exit · Hidden cancel link · Forced survey · Endless retention screens · Pause replaces cancel | Give cancellation a direct path and explain the effective date and access change. |
| **R09** Ambiguous downgrades | Limit changes unexplained · Stored files affected silently · Seats removed without preview · Credit unclear · Current plan stops unexpectedly | Preview the differences and when they take effect before confirmation. |
| **R10** Receipt gaps | No order reference · No itemized total · No delivery estimate · No way to correct address · No support route | Provide a durable record with status and appropriate next steps. |

### Consent, privacy and manipulation

| Pattern | Five examples | Practical edit |
|---|---|---|
| **R11** False scarcity | Countdown restarts · Only two left forever · Phantom competing buyer · Permanent final sale · Invented invite limit | Use real inventory or a real deadline with its scope. Remove artificial pressure. |
| **R12** Shame buttons | No thanks, I hate saving · I prefer to struggle · I don’t care about security · I’ll stay mediocre · No, I dislike good deals | Label refusal neutrally. “No thanks” or “Continue without reminders.” |
| **R13** Visual coercion | Reject in faint gray · Accept fills screen · Decline hidden below fold · Close mimics consent · Opt-out looks disabled | Make materially different choices equally understandable and usable. |
| **R14** Consent bundling | Newsletter tied to purchase · Analytics mixed with essential functions · One switch for unrelated partners · Public profile tied to signup · Sharing tied to basic access | Separate independent purposes and explain what each choice enables. |
| **R15** Nagging | Prompt returns after refusal · Dismissal lasts seconds · New popup on every route · Upgrade interrupts repeated task · Rating request after failure | Respect the decision and ask again only when context has meaningfully changed. |
| **R16** Data overreach | Phone for PDF download · Birthday for product search · Home address for newsletter · Contact list for one invite · Precise location for country selection | Request the least information needed and explain surprising requests. |
| **R17** Sharing ambiguity | Anyone with link hidden · External guests unmarked · Public preview looks private · Inherited access omitted · Recipients concealed behind count | Preview who can access what before sharing. |
| **R18** Exposure by default | Private message on shared display · Full personal details in notification · Sensitive data in page title · Client name in public example · Real records in sales demo | Minimize exposed information and choose appropriate previews for the setting. |
| **R19** Unclear deletion | Archive labeled delete · Local removal presented as global · Account closure confused with logout · Retention period omitted · Shared copies ignored | Explain the actual scope, timing and recovery window of removal. |
| **R20** Communication traps | Unsubscribe requires login maze · Marketing returns after profile edit · Mute applies to one thread only · All alerts mixed with tips · No visible preference state | Give durable, understandable controls per channel and purpose. |

### AI features and generated content

| Pattern | Five examples | Practical edit |
|---|---|---|
| **R21** AI garnish | Generate button on basic sort · Sparkles on ordinary search · Copilot label on FAQ · AI badge on manual filter · Intelligent label on static rules | Name the useful action. Identify automation where it affects trust or control. |
| **R22** Pretend cognition | I deeply understand you · I spent hours researching · I remember everything · I felt inspired · I personally tested this | Describe actual inputs, supported capabilities and completed checks. |
| **R23** Fabricated action | Email sent when only drafted · File saved with no file · Meeting booked without confirmation · Changes deployed after local edit · Review complete after partial read | Tie each outcome to an observable result and distinguish preparation from execution. |
| **R24** Opaque generation scope | Unclear selected text · Whole document rewritten unexpectedly · Wrong attachment used · Hidden workspace source · Previous draft silently reused | Show the target and relevant sources before a consequential transformation. |
| **R25** Unreviewable edits | Rewrite replaces original · No change comparison · Accept all only · Reverted edits return · Formatting silently stripped | Preserve the original and let users inspect and accept meaningful changes. |
| **R26** Fake grounding | Source list unrelated to claim · Invented quotation · Citation opens search page · Page reference outside document · Generated summary cites itself | Check that each reference supports the specific statement in context. |
| **R27** Performative waiting | Thinking deeply · Consulting experts · Checking thousands of sources · Optimizing perfection · Putting on finishing touches | Show actual observable stages when available. A plain waiting state is enough otherwise. |
| **R28** Exposed generation instructions | System instructions in answer · Tool arguments in report · Planning notes in email · Raw structured response in article · Hidden rubric in slide | Separate working material from audience-facing content and inspect the rendered result. |
| **R29** Chat as a barrier | Prompt required to sort · Conversation needed to download · Bot gate before support · Free text for exact date choice · Chat required to change one setting | Provide a direct control for predictable work and use conversation where it adds flexibility. |
| **R30** Overconfident suggestions | Predicted date looks confirmed · Generated amount appears approved · Suggested recipient preselected · Summary hides conflicting sources · Draft published without review | Distinguish suggestions from records and let people verify high-impact choices. |

### Email, notifications and support

| Pattern | Five examples | Practical edit |
|---|---|---|
| **R31** Empty subjects | Quick question · Following up · Important update · Hello · Action required | Name the object and action. “Approve the May rota by Thursday.” |
| **R32** Ceremonial lead-in | I am writing to inform you · Just wanted to reach out · Allow me to take this opportunity · As per our previous correspondence · With reference to the above | Start with the request or news when the relationship and context permit. |
| **R33** Vague follow-up | Any update? · Just checking in · Bumping this · Thoughts? · Please advise | Restate the open question and the date by which the answer matters. |
| **R34** Attachment confusion | Please find attached without file · Unexplained link · Three versions with no preferred copy · Filename differs from body · Recipient cannot open attachment | Name the file, what to do with it and the relevant version. Check access. |
| **R35** Overbroad thread | Internal notes forwarded · Unrelated quoted history · Stale approval chain · Old recipient list reused · Conflicting instructions buried below | Send the minimum relevant context to the intended people and restate the current decision. |
| **R36** Notification bait | You won’t believe this · Something awaits · Open to find out · Don’t miss out · We have news | State the event and why opening the message would help. |
| **R37** Robotic support | Your feedback is valuable · We appreciate your patience · Please bear with us · We take this seriously · Your ticket is important | Give a case reference, current status and next update if known. |
| **R38** Canned troubleshooting | Restart for every issue · Repeat steps already tried · Resend details already provided · Generic article unrelated to error · Reset proposed without consequences | Acknowledge known facts and suggest the next relevant, proportionate check. |
| **R39** Closure without resolution | Closed after auto-reply · Fixed means escalated · Resolved on internal handoff · No reopen route · Silence treated as confirmation | Explain what changed and how to report a continuing problem. |
| **R40** Signature clutter | Giant banner · Five slogans · Broken social images · Repeated mobile footer · Old campaign promotion | Keep the identity, useful contacts and required notices appropriate to the message. |

### Domain-specific failures

| Pattern | Five examples | Practical edit |
|---|---|---|
| **R41** Developer documentation | Install command lacks prerequisites · Example omits imports · Output mismatches example · Deprecated syntax unmarked · Copy button includes prompt character | Run the example from a clean starting point and show the expected result. |
| **R42** Command-line tools | Progress mixed into data output · Error reports success · Destructive default hidden · Help omits required argument · Color-only failure message | Separate results from diagnostics and expose behavior before execution. |
| **R43** Industrial displays | Acknowledged reads as cleared · Last good value looks current · Manual mode hidden · Sensor fault looks like zero · Alarm text omits equipment | Preserve equipment identity, reading quality, mode and event state in the operator’s view. |
| **R44** Business systems | Wrong company on invoice preview · Draft and posted records look alike · Currency inherited invisibly · Approval owner missing · Reversal appears as deletion | Display the entity, lifecycle state and consequence of posting or reversing. |
| **R45** Scheduling | End time before start · Invitees hidden · Recurring edit affects all dates silently · Canceled meeting still appears active · Link opens wrong occurrence | Preview participants, timezone and affected occurrences before sending changes. |
| **R46** File management | Move looks like copy · Replacement without preview · Same-name files indistinguishable · Shared folder scope unclear · Download creates unexplained archive | Show source, destination and conflict handling before a significant change. |
| **R47** Content editors | Preview differs from publication · Paste brings invisible styles · Autosave overwrites published copy · Undo crosses documents · Comments appear in final output | Separate drafting, review and publication. Test the delivered view. |
| **R48** Learning products | Progress measured by clicks · Quiz explains nothing · Locked answer after error · Video watch time equals mastery · Streak replaces learning objective | Let learners demonstrate the skill and explain why an answer works. |
| **R49** Portfolio sites | Demo link leads to screenshot · Team project implies solo work · Concept presented as client work · No explanation of contribution · Results claimed without baseline | State the brief, personal contribution, constraints and evidence of outcome. |
| **R50** Physical products | No dimensions · Photos hide scale · Compatibility list missing · Accessories pictured but excluded · Variant image never changes | Show what arrives, how it fits and which selection the image represents. |

[Back to index](#find-a-pattern)

## Review checklist

Fix issues in order of consequence. A false payment status takes priority over an overused gradient.

### Before release

- [ ] Check the most consequential claim against its evidence. Confirm what was actually done, sent, saved or approved.
- [ ] Check the audience. Inspect visible content, comments, metadata, screenshots, links and attachments.
- [ ] Make cost, timing, scope, uncertainty and irreversible effects clear before commitment.
- [ ] Complete the main task, cancel it midway, try invalid input and recover from a failure.
- [ ] Try empty, filtered, stale, offline, partial, permission-denied and long-content states.
- [ ] Check the task on a narrow screen, with enlarged text, with a keyboard and with reduced motion.
- [ ] Open the final file or live view as the recipient. Follow the links and check the exported result.

### Editorial pass

- [ ] Read headings and buttons alone. Can someone tell what is offered, what happens next and what it costs?
- [ ] Cover the brand name. Could the same copy sell a bank, a recipe app and a freight service unchanged?
- [ ] Search for “as requested,” “I couldn’t,” “not verified,” “insert here,” “TBD,” “lorem,” “undefined,” “built with” and “set in.” Review every match in context.
- [ ] Remove one decorative layer at a time. Keep what improves recognition, comprehension, identity or intentional expression.
- [ ] Look for elements that appear interactive. Try each one. Check whether anything important looks inert.
- [ ] Read the last paragraph. Stop at the last sentence that adds a fact, decision, instruction or earned ending.

### Recording a finding

Record the location, pattern ID, observed behavior, consequence, smallest useful change and a test that would prove the change worked.

**Example** — Invoice list, P36. “Select all” checks 25 visible rows, but the archive action targets 248 matches. Show the scope and count before confirmation. Test both selections across two pages and verify that only the chosen records move.

[Back to index](#find-a-pattern)
