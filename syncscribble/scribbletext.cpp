#include <map>
#include <memory>
#include <set>
#include "scribblearea.h"
#include "scribbledoc.h"
#include "scribbleapp.h"

// Typed text
// A typed word is one <text> element (class write-text), sized and placed to fit in a ruled line, so that
//  the ruled tools (select, erase, insert space) treat it like a handwritten word.
// For typing, the page is read as a flow of words: typed words and handwritten words (strokes on a line
//  closer to each other than the word gap).  The end of a line is a wrap if the first word of the next
//  line would not fit after its last word, else the end of a paragraph.  Nothing about this is stored: it
//  is read from the page each time, so what is edited is what is shown.
// The lines read for a session are the non-empty lines around the tap, up to an empty line or a line of a
//  drawing (a stroke much taller than a line, or an image).  They are edited as one text, in which a
//  handwritten word is one character (TEXT_INK_MARK) and a paragraph end is a new line.  Words are laid
//  out again from that text: a word keeps its place while the words before it on its line are unchanged;
//  otherwise it follows the previous word, wraps to the next line when it does not fit, and is pulled
//  back to the previous line when it fits there.  Content below moves up or down by the change in the
//  number of lines.  On a line of a drawing, only the typed words at the tap are read (a label): they do
//  not wrap and nothing else moves.
// Nothing is changed in the page until the session ends: words read from the page are moved by a pending
//  transform, removed ones are hidden, and new typed words and the caret are drawn on top of the page.
//  Ending the session makes all changes as a single undo step.

const char* ScribbleArea::TEXT_INK_MARK = "\xEF\xBF\xBC";  // U+FFFC, object replacement character

// baseline of a typed word, above the bottom of its line, and font size, both as fraction of y ruling
static const Dim TEXT_BASELINE = 0.2;
static const Dim TEXT_MIN_SIZE = 0.3;
static const Dim TEXT_MAX_SIZE = 0.8;
// a stroke taller than this many lines is part of a drawing
static const Dim TEXT_DRAWING_LINES = 2;
// gap between a word joined to a line and a handwritten word, in word gaps (as Selection::reflowStrokes)
static const Dim TEXT_INK_JOIN = 1.25;
static const size_t TEXT_MARK_LEN = 3;

static bool isCont(char c) { return (c & 0xC0) == 0x80; }  // not the first byte of a code point
static bool isSepCh(char c) { return (unsigned char)(c) <= ' '; }  // space or new line
static bool isMarkAt(const std::string& s, size_t ii) { return s.compare(ii, TEXT_MARK_LEN, ScribbleArea::TEXT_INK_MARK) == 0; }
// is there a character of a typed word at / before byte ii?
static bool wordCharAt(const std::string& s, size_t ii) { return ii < s.size() && !isSepCh(s[ii]) && !isMarkAt(s, ii); }
static bool wordCharBefore(const std::string& s, size_t ii)
{
  return ii > 0 && !isSepCh(s[ii-1]) && !(ii >= TEXT_MARK_LEN && isMarkAt(s, ii - TEXT_MARK_LEN));
}

static int countChars(const std::string& s, size_t end)
{
  int n = 0;
  for(size_t ii = 0; ii < end && ii < s.size(); ++ii)
    if(!isCont(s[ii])) ++n;
  return n;
}

static size_t byteOffset(const std::string& s, int nchars)
{
  size_t ii = 0;
  for(int n = 0; ii < s.size(); ++ii) {
    if(!isCont(s[ii]) && n++ == nchars) break;
  }
  return ii;
}

struct ScribbleArea::TextSession
{
  struct CaretPos { Dim x; int line; };

  struct Word
  {
    int id = 0;
    bool ink = false;  // handwritten (or anything else that is not a typed word)
    std::string text;  // of a typed word
    std::vector<Element*> elems;  // word read from the page: its elements
    Element* preview = NULL;  // new typed word; not in the page
    size_t a = 0, b = 0;  // bytes of the word in the text
    Dim width = 0;
    Dim inkLeft = 0;  // new typed word: left edge of its glyphs from its origin
    std::vector<Dim> caretX;  // typed word: caret before each code point, from its left edge
    // as read from the page
    int line0 = 0;
    Dim left0 = 0;
    bool first0 = false;  // first word of its line
    int prev0 = 0;  // else id of the word before it,
    Dim gap0 = 0;  // the gap between them
    int nsp0 = 0;  // and the number of spaces that stands for it in the text
    // layout
    int line = 0;
    Dim left = 0;
    bool wrapped = false;  // starts a line because it did not fit in the previous one

    bool original() const { return !elems.empty(); }
  };

  Page* page = NULL;
  bool label = false;  // on a line of a drawing
  int firstLine = 0, lastLine = 0;  // lines read from the page
  int shift = 0;  // lines by which the first line is moved (empty line above removed)
  int tailExtra = 0;  // lines by which content below is moved in addition (empty line below removed)
  bool emptyAbove = false, emptyBelow = false;  // such lines exist
  bool drawingAbove = false;  // the line above is one of a drawing
  Dim firstLeft = 0;  // left edge of the first line
  Dim anchorLeft = 0;  // left edge of the line that starts at anchorPos: the empty line that was tapped
  long anchorPos = -1;
  Dim fontSize = 0;
  Dim spaceW = 0;
  Dim minWordGap = 0;
  Color color = Color::BLACK;
  Dim yRuleOffset = 0;
  Rect pageSize;
  int nextId = 1;

  Selection* old = NULL;  // words removed from the text (hidden)
  Selection* flow = NULL;  // words read from the page that are in the text
  Selection* tail = NULL;  // content below the lines read

  std::vector<std::unique_ptr<Word>> words;  // in the order of the text
  std::vector<CaretPos> carets;  // caret position before each code point, and after the last
  std::vector<CaretPos> breaks;  // ends of paragraphs
  std::string text;
  std::string initialText;
  int cursor = 0;
  int initialCursor = 0;
  int endLine = 0;
  Rect caretRect;
  int selStart = 0, selEnd = 0;  // selected characters: [selStart, selEnd)
  Rect selRect;  // area drawn for them
  Element* pilcrow = NULL;

  Dim rightLimit() const { return label ? MAX_DIM : page->width() - 0.5*minWordGap; }
  Dim gapFor(bool aink, bool bink, int nsp) const;
  int spacesFor(bool aink, bool bink, Dim gap) const;
  void measure(Word* w, Element* el, Dim width);
  std::unique_ptr<Word> newTyped(const std::string& s);
  void discard(Word* w);
  bool applyText(std::string& t1, int& cursor);
  void layout();
  void place();
  bool changed() const;
  Rect extent() const;
  Rect wordsBBox() const;
};

static Element* createTextWord(const std::string& word, Dim fontsize, Color color)
{
  SvgText* node = new SvgText();
  node->addText(word.c_str());
  node->addClass(Element::TEXT_WORD_CLASS);
  // a generic family, so the file shows a sensible font elsewhere; here it falls back to the default font
  node->setAttribute("font-family", "sans-serif");
  node->setAttribute("font-size", fstring("%.4g", fontsize).c_str());
  setSvgFillColor(node, color);
  return new Element(node);
}

static void setPendingOffset(Element* s, Point offset)
{
  Point old(s->pendingTransform().xoffset(), s->pendingTransform().yoffset());
  if(!approxEq(offset, old, 0.01))
    s->applyTransform(ScribbleTransform().translate(offset - old));
}

// gap for nsp spaces between two words, and the number of spaces for a gap.  A handwritten word keeps a
//  word gap to its neighbors even with no space in the text
Dim ScribbleArea::TextSession::gapFor(bool aink, bool bink, int nsp) const
{
  if(aink || bink)
    return TEXT_INK_JOIN*minWordGap + std::max(0, nsp - 1)*spaceW;
  return std::max(0, nsp)*spaceW;
}

int ScribbleArea::TextSession::spacesFor(bool aink, bool bink, Dim gap) const
{
  if(aink || bink)
    gap -= TEXT_INK_JOIN*minWordGap - spaceW;
  return std::max(1, int(std::floor(gap/spaceW + 0.5)));
}

// caret positions in a typed word of the given width, from the glyphs of el, which has the same text
void ScribbleArea::TextSession::measure(Word* w, Element* el, Dim width)
{
  SvgText* node = static_cast<SvgText*>(el->node);
  std::vector<GlyphPosition> glyphs = SvgDocument::sharedBoundsCalc->glyphPositions(node);
  Dim left = 0, right = 0;
  for(size_t ii = 0; ii < glyphs.size(); ++ii) {
    left = ii > 0 ? std::min(left, Dim(glyphs[ii].left)) : Dim(glyphs[ii].left);
    right = ii > 0 ? std::max(right, Dim(glyphs[ii].right)) : Dim(glyphs[ii].right);
  }
  w->inkLeft = left;
  w->width = width > 0 ? width : right - left;
  Dim scale = right > left ? w->width/(right - left) : 1;
  w->caretX.clear();
  size_t gg = 0;
  for(size_t kk = 0; kk < w->text.size(); ++kk) {
    if(isCont(w->text[kk])) continue;
    while(gg < glyphs.size() && glyphs[gg].idx < kk) ++gg;
    w->caretX.push_back(scale*((gg < glyphs.size() ? Dim(glyphs[gg].x) : right) - left));
  }
}

std::unique_ptr<ScribbleArea::TextSession::Word> ScribbleArea::TextSession::newTyped(const std::string& s)
{
  std::unique_ptr<Word> w(new Word);
  w->id = nextId++;
  w->text = s;
  w->preview = createTextWord(s, fontSize, color);
  SvgText* node = static_cast<SvgText*>(w->preview->node);
  node->m_x = {0};
  node->m_y = {0};
  measure(w.get(), w->preview, 0);
  return w;
}

// a word is no longer in the text
void ScribbleArea::TextSession::discard(Word* w)
{
  for(Element* s : w->elems) {
    setPendingOffset(s, Point(0, 0));
    flow->removeStroke(s);
    old->addStroke(s);
  }
  if(w->preview)
    w->preview->deleteNode();
  w->preview = NULL;
}

// Set the text.  It is compared with the current text to find the words that are unchanged, which are
//  kept; the others are made again.  The text and the cursor (number of code points before it) are
//  corrected where the text cannot be taken as given; returns true if they were.
bool ScribbleArea::TextSession::applyText(std::string& t1, int& cursor)
{
  const std::string t0 = text;
  const size_t len0 = t0.size();
  const int prevcursor = this->cursor;
  bool corrected = false;
  size_t cb = byteOffset(t1, cursor);
  if(label) {
    // a label is a single line
    for(size_t ii = 0; ii < t1.size();) {
      if(t1[ii] != '\n') { ++ii; continue; }
      t1.erase(ii, 1);
      if(cb > ii) --cb;
      corrected = true;
    }
  }

  // common start and end of the old and the new text; the text after the cursor is unchanged by typing
  //  and deleting, which settles which of several equal characters was the one removed
  size_t pfx = 0, sfx = 0;
  auto diff = [&](bool usecursor){
    const size_t len1 = t1.size();
    const size_t n = std::min(len0, len1);
    pfx = 0;
    sfx = 0;
    if(usecursor && len1 - cb <= len0 && t0.compare(len0 - (len1 - cb), std::string::npos, t1, cb, std::string::npos) == 0)
      sfx = len1 - cb;
    else
      while(sfx < n && t0[len0-1-sfx] == t1[len1-1-sfx]) ++sfx;
    while(pfx < n - sfx && t0[pfx] == t1[pfx]) ++pfx;
    while(pfx > 0 && ((pfx < len0 && isCont(t0[pfx])) || (pfx < len1 && isCont(t1[pfx])))) --pfx;
    while(sfx > 0 && (isCont(t0[len0-sfx]) || isCont(t1[len1-sfx]))) --sfx;
  };
  diff(true);

  // joining two lines leaves a space between their words, and never makes one word of two
  if(t1.size() == pfx + sfx && len0 == pfx + sfx + 1) {
    char removed = t0[pfx];
    bool between = pfx > 0 && !isSepCh(t1[pfx-1]) && pfx < t1.size() && !isSepCh(t1[pfx]);
    if(removed == '\n' && between) {
      t1.insert(pfx, 1, ' ');
      cb = pfx;
      corrected = true;
      diff(false);
    }
    else if(removed == ' ' && between) {
      // the space at a wrap: only the cursor moves, to the end of the line above for backspace
      for(auto& w : words) {
        if(w->a == pfx + 1 && w->wrapped) {
          int nchars = countChars(t0, pfx);
          t1 = t0;
          cursor = prevcursor > nchars ? nchars : nchars + 1;
          return true;
        }
      }
    }
  }

  // a handwritten word cannot be inserted
  for(size_t ii = pfx; ii + TEXT_MARK_LEN <= t1.size() - sfx;) {
    if(!isMarkAt(t1, ii)) { ++ii; continue; }
    t1.erase(ii, TEXT_MARK_LEN);
    if(cb > ii) cb -= std::min(TEXT_MARK_LEN, cb - ii);
    corrected = true;
  }
  const size_t len1 = t1.size();
  const long delta = long(len1) - long(len0);

  // words kept at the start and at the end
  size_t k0 = 0;
  for(; k0 < words.size(); ++k0) {
    Word* w = words[k0].get();
    if(!(w->b < pfx || (w->b == pfx && (w->ink || !wordCharAt(t1, pfx))))) break;
  }
  const size_t sfx0 = len0 - sfx;  // start of the common end in the old text
  size_t k1 = words.size();
  for(; k1 > k0; --k1) {
    Word* w = words[k1-1].get();
    if(!(w->a > sfx0 || (w->a == sfx0 && (w->ink || !wordCharBefore(t1, sfx0 + delta))))) break;
  }
  // words between them are made from the new text
  size_t m0 = k0 > 0 ? words[k0-1]->b : 0;
  size_t m1 = k1 < words.size() ? words[k1]->a + delta : len1;
  std::vector<std::unique_ptr<Word>> next;
  for(size_t kk = 0; kk < k0; ++kk)
    next.push_back(std::move(words[kk]));
  for(size_t ii = m0; ii < m1;) {
    size_t jj = ii;
    while(jj < m1 && wordCharAt(t1, jj)) ++jj;
    if(jj == ii) {
      ii += isMarkAt(t1, ii) ? TEXT_MARK_LEN : 1;
      continue;
    }
    std::unique_ptr<Word> w = newTyped(t1.substr(ii, jj - ii));
    w->a = ii;
    w->b = jj;
    next.push_back(std::move(w));
    ii = jj;
  }
  for(size_t kk = k0; kk < k1; ++kk)
    discard(words[kk].get());
  for(size_t kk = k1; kk < words.size(); ++kk) {
    words[kk]->a += delta;
    words[kk]->b += delta;
    next.push_back(std::move(words[kk]));
  }
  words.swap(next);
  if(anchorPos > long(pfx))
    anchorPos = anchorPos >= long(sfx0) ? anchorPos + delta : long(pfx);
  text = t1;
  cursor = countChars(t1, cb);
  return corrected;
}

// place the words of the text on lines, and find the caret positions
void ScribbleArea::TextSession::layout()
{
  const Dim rlimit = rightLimit();
  carets.clear();
  breaks.clear();
  size_t pos = 0, ti = 0;
  int line = firstLine + shift;
  Dim curLeft = firstLeft;  // left edge of the line
  Dim x = 0;  // right edge of the last word placed in the line
  int nsp = 0;  // spaces since
  bool linestart = true;
  bool inplace = false;  // the words placed in the line are where they were in the page
  Word* prev = NULL;
  // start the line of the text from byte p: with the left edge it had in the page, if it is known
  auto beginLine = [&](size_t p){
    size_t q = p;
    while(q < text.size() && isSepCh(text[q]) && text[q] != '\n') ++q;
    Word* w = ti < words.size() && words[ti]->a == q ? words[ti].get() : NULL;
    if(w && w->first0)
      curLeft = w->left0;
    else if(long(p) == anchorPos)
      curLeft = anchorLeft;
    x = curLeft;
    nsp = 0;
    linestart = true;
    inplace = false;
    prev = NULL;
  };
  beginLine(0);
  while(pos < text.size() && ti <= words.size()) {
    char c = text[pos];
    if(c == '\n') {
      carets.push_back({x + nsp*spaceW, line});
      breaks.push_back({x + nsp*spaceW, line});
      ++line;
      ++pos;
      beginLine(pos);
      continue;
    }
    if(isSepCh(c)) {
      carets.push_back({x + nsp*spaceW, line});
      ++nsp;
      ++pos;
      continue;
    }
    if(ti >= words.size()) break;  // cannot happen: every other character is in a word
    Word* w = words[ti].get();
    Dim wx = 0;
    bool exact = false;
    w->wrapped = false;
    if(linestart) {
      wx = curLeft + nsp*spaceW;
      exact = w->first0 && nsp == 0;
    }
    else {
      // the gap to the previous word is kept as long as the two are still neighbors
      bool samegap = w->original() && w->prev0 == prev->id && nsp == w->nsp0;
      exact = inplace && samegap;
      wx = x + (samegap ? w->gap0 : gapFor(prev->ink, w->ink, nsp));
      // a word that does not fit starts the next line; spaces before it are dropped.  Words that have
      //  not moved are left alone, even beyond the right edge
      if(!exact && wx + w->width > rlimit) {
        ++line;
        if(w->first0)
          curLeft = w->left0;
        wx = curLeft;
        exact = w->first0;
        w->wrapped = true;
      }
    }
    w->line = line;
    w->left = wx;
    if(w->ink)
      carets.push_back({wx, line});
    else {
      for(Dim cx : w->caretX)
        carets.push_back({wx + cx, line});
    }
    x = wx + w->width;
    nsp = 0;
    linestart = false;
    inplace = exact;
    prev = w;
    pos = w->b;
    ++ti;
  }
  carets.push_back({x + nsp*spaceW, line});
  breaks.push_back({x + nsp*spaceW, line});
  endLine = line;
}

// move the words, and the content below, to where layout() placed them
void ScribbleArea::TextSession::place()
{
  const Dim yruling = page->yruling(true);
  for(auto& w : words) {
    if(w->original()) {
      Point offset(w->left - w->left0, (w->line - w->line0)*yruling);
      for(Element* s : w->elems)
        setPendingOffset(s, offset);
    }
    else {
      SvgText* node = static_cast<SvgText*>(w->preview->node);
      Dim linetop = page->getYforLine(w->line);
      node->m_x = {w->left - w->inkLeft};
      node->m_y = {linetop + (1 - TEXT_BASELINE)*yruling};
      node->invalidate(false);
      // a word belongs to the line it was placed on, whatever the shape of its glyphs
      w->preview->setCom(Point(w->left + w->width/2, linetop + yruling/2));
    }
  }
  flow->invalidateBBox();
  if(tail) {
    Dim dy = (endLine - lastLine + tailExtra)*yruling;
    for(Element* s : tail->strokes)
      setPendingOffset(s, Point(0, dy));
    tail->invalidateBBox();
  }
}

// is there anything to change in the page?
bool ScribbleArea::TextSession::changed() const
{
  if(old->count() > 0)
    return true;
  for(auto& w : words) {
    if(!w->original() || w->line != w->line0 || std::abs(w->left - w->left0) > 0.01)
      return true;
  }
  return tail && tail->count() > 0 && endLine - lastLine + tailExtra != 0;
}

// lines of the session, as wide as the page or more
Rect ScribbleArea::TextSession::extent() const
{
  const Dim yruling = page->yruling(true);
  int top = std::min(firstLine, firstLine + shift), bottom = std::max(lastLine, endLine);
  Dim right = page->width();
  for(auto& w : words) {
    top = std::min(top, w->line);
    bottom = std::max(bottom, w->line);
    right = std::max(right, w->left + w->width);
  }
  return Rect::ltrb(0, page->getYforLine(top) - yruling, right + yruling, page->getYforLine(bottom + 1) + yruling);
}

Rect ScribbleArea::TextSession::wordsBBox() const
{
  const Dim yruling = page->yruling(true);
  Rect r;
  for(auto& w : words) {
    Dim linetop = page->getYforLine(w->line);
    r.rectUnion(Rect::ltrb(w->left, linetop, w->left + w->width, linetop + yruling));
  }
  return r;
}

// typed word at pos; if there is none, the typed word just before pos on the same line (*after = true)
Element* ScribbleArea::textWordAt(Point pos, bool* after) const
{
  const Dim yruling = currPage->yruling(true);
  *after = false;
  Element* hit = NULL;
  Dim hitdist = MAX_DIM;
  for(Element* s : currPage->children()) {
    if(!s->isTextWord()) continue;
    Rect b = s->bbox();
    Dim pad = 0.5*s->textWordSpace();
    if(pos.x < b.left - pad || pos.x > b.right + pad || pos.y < b.top - 0.3*yruling || pos.y > b.bottom + 0.3*yruling)
      continue;
    Dim d = (b.center() - pos).dist();
    if(d < hitdist) {
      hit = s;
      hitdist = d;
    }
  }
  if(hit)
    return hit;
  // nearest element before pos on the line
  int line = currPage->getLine(pos.y);
  Element* prev = NULL;
  for(Element* s : currPage->children()) {
    if(currPage->getLine(s) != line || s->bbox().right > pos.x) continue;
    if(!prev || s->bbox().right > prev->bbox().right)
      prev = s;
  }
  if(prev && prev->isTextWord() && pos.x - prev->bbox().right < 1.5*yruling) {
    *after = true;
    return prev;
  }
  return NULL;
}

// start typing at pos: read the lines around it and place the caret at the nearest position
// start typing at pos; place: 0 for the position nearest to pos, -1 for the start and 1 for the end of
//  the line of pos
bool ScribbleArea::textBegin(Point pos, int place)
{
  textEnd(true);
  Page* page = currPage;
  const Dim yruling = page->yruling(true);
  if(yruling <= 0 || !page->contentNode) {
    if(app)
      app->textInputEnd();
    return false;
  }
  TextSession* ts = new TextSession;
  ts->page = page;
  ts->pageSize = page->rect();
  ts->minWordGap = reflowWordSep * yruling;
  bool after = false;
  Element* hit = textWordAt(pos, &after);
  // on an unruled page, lines are defined for the session: by the typed word at pos, else centered on pos
  if(page->yruling() == 0) {
    Dim linetop = (hit ? hit->com().y : pos.y) - yruling/2;
    page->yRuleOffset = linetop - yruling*floor(linetop/yruling);
  }
  ts->yRuleOffset = page->yRuleOffset;
  const int tapline = hit && page->yruling() == 0 ? page->getLine(hit) : page->getLine(pos.y);

  // content of each line, and the lines of drawings
  std::map<int, std::vector<Element*>> lines;
  std::set<int> drawing;
  for(Element* s : page->children()) {
    if(s->isBookmark()) continue;
    lines[page->getLine(s)].push_back(s);
    Rect b = s->bbox();
    if(!s->isTextWord() && (b.height() > TEXT_DRAWING_LINES*yruling || s->node->type() == SvgNode::IMAGE)) {
      for(int l = page->getLine(b.top + 0.01*yruling); l <= page->getLine(b.bottom - 0.01*yruling); ++l)
        drawing.insert(l);
    }
  }
  for(auto& l : lines) {
    std::stable_sort(l.second.begin(), l.second.end(),
        [](Element* a, Element* b){ return a->bbox().left < b->bbox().left; });
  }
  auto isTyped = [](Element* s){
    if(!s->isTextWord()) return false;
    std::string t = static_cast<SvgText*>(s->node)->text();
    for(size_t ii = 0; ii < t.size(); ++ii)
      if(!wordCharAt(t, ii)) return false;
    return !t.empty();
  };

  ts->label = drawing.count(tapline) > 0;
  int first = tapline, last = tapline;
  if(!ts->label) {
    while(lines.count(first - 1) && !drawing.count(first - 1)) --first;
    while(lines.count(last + 1) && !drawing.count(last + 1)) ++last;
    ts->emptyAbove = first > 0 && !lines.count(first - 1) && !drawing.count(first - 1);
    ts->emptyBelow = !lines.count(last + 1) && !drawing.count(last + 1);
    ts->drawingAbove = drawing.count(first - 1) > 0;
  }
  ts->firstLine = first;
  ts->lastLine = last;

  // a label: the typed words at pos that follow each other closely
  std::vector<Element*> labelwords;
  if(ts->label) {
    std::vector<Element*>& els = lines[tapline];
    auto it = hit && isTyped(hit) ? std::find(els.begin(), els.end(), hit) : els.end();
    if(it != els.end()) {
      auto i0 = it, i1 = it;
      while(i0 != els.begin() && isTyped(*(i0-1)) && (*i0)->bbox().left - (*(i0-1))->bbox().right < 2*yruling) --i0;
      while(i1 + 1 != els.end() && isTyped(*(i1+1)) && (*(i1+1))->bbox().left - (*i1)->bbox().right < 2*yruling) ++i1;
      labelwords.assign(i0, i1 + 1);
    }
  }

  // font and color: of the typed text nearest to pos, else as configured
  Element* style = hit && isTyped(hit) ? hit : NULL;
  for(int l = tapline; !style && l >= first; --l) {
    if(!lines.count(l) || ts->label) continue;
    for(Element* s : lines[l])
      if(!style && isTyped(s)) style = s;
  }
  for(int l = tapline + 1; !style && l <= last; ++l) {
    if(ts->label) break;
    for(Element* s : lines[l])
      if(!style && isTyped(s)) style = s;
  }
  if(style) {
    Dim scale = style->node->hasTransform() ? style->node->getTransform().avgScale() : 1;
    ts->fontSize = scale * style->node->getFloatAttr("font-size", 0.6*yruling);
    ts->color = style->node->getColorAttr("fill", Color::BLACK);
  }
  else {
    ts->fontSize = yruling * std::max(TEXT_MIN_SIZE, std::min(Dim(cfg->Float("textSize", 0.6f)), TEXT_MAX_SIZE));
    ts->color = currPen()->color.opaque();
  }
  ts->spaceW = Element::TEXT_SPACE_EM * ts->fontSize;

  // the words of each line and the text
  ts->old = new Selection(page, Selection::STROKEDRAW_NONE);
  ts->flow = new Selection(page, Selection::STROKEDRAW_NORMAL);
  std::string text;
  typedef TextSession::Word Word;
  Word* lastword = NULL;  // last word of the previous line
  Dim lastright = 0;
  for(int l = first; l <= last; ++l) {
    const std::vector<Element*>& els = ts->label ? labelwords : lines[l];
    if(lastword || l > first) {
      // the end of the previous line: a wrap if the first word of this line would not fit there
      Dim firstwidth = 0;
      bool firstink = true;
      for(Element* s : els) {
        if(isTyped(s)) {
          firstink = false;
          firstwidth = s->bbox().width();
        }
        break;
      }
      if(firstink && !els.empty()) {
        Dim right = els.front()->bbox().right;
        for(Element* s : els) {
          if(s != els.front() && (isTyped(s) || s->bbox().left - right >= ts->minWordGap)) break;
          right = std::max(right, s->bbox().right);
        }
        firstwidth = right - els.front()->bbox().left;
      }
      bool soft = lastword && !els.empty()
          && lastright + ts->gapFor(lastword->ink, firstink, 1) + firstwidth > ts->rightLimit();
      text += soft ? ' ' : '\n';
    }
    if(els.empty() && l == tapline)
      ts->anchorPos = long(text.size());
    Word* prev = NULL;
    Dim right = 0;
    for(Element* s : els) {
      Rect b = s->bbox();
      bool typed = isTyped(s);
      if(!typed && prev && prev->ink && b.left - right < ts->minWordGap) {
        // one more stroke of the handwritten word
        prev->elems.push_back(s);
        right = std::max(right, b.right);
        prev->width = right - prev->left0;
        ts->flow->addStroke(s);
        continue;
      }
      std::unique_ptr<Word> w(new Word);
      w->id = ts->nextId++;
      w->ink = !typed;
      w->elems.push_back(s);
      w->line0 = l;
      w->left0 = b.left;
      w->width = b.width();
      w->first0 = !prev;
      if(prev) {
        w->prev0 = prev->id;
        w->gap0 = b.left - right;
        w->nsp0 = ts->spacesFor(prev->ink, w->ink, w->gap0);
        text.append(w->nsp0, ' ');
      }
      w->a = text.size();
      if(typed) {
        w->text = static_cast<SvgText*>(s->node)->text();
        Element* twin = createTextWord(w->text, ts->fontSize, ts->color);
        static_cast<SvgText*>(twin->node)->m_x = {0};
        static_cast<SvgText*>(twin->node)->m_y = {0};
        ts->measure(w.get(), twin, b.width());
        twin->deleteNode();
        text += w->text;
      }
      else
        text += TEXT_INK_MARK;
      w->b = text.size();
      ts->flow->addStroke(s);
      right = b.right;
      prev = w.get();
      ts->words.push_back(std::move(w));
    }
    lastword = prev;
    lastright = right;
  }

  // left edge of text typed on an empty line: aligned with the lines above, or at the margin
  ts->anchorLeft = pos.x;
  if(ts->anchorPos >= 0 && !ts->label) {
    Dim refleft = NaN;
    for(int l = tapline - 1; l >= tapline - 4 && std::isnan(refleft); --l) {
      if(lines.count(l) && !drawing.count(l))
        refleft = lines[l].front()->bbox().left;
    }
    if(!std::isnan(refleft) && std::abs(pos.x - refleft) < 2*yruling)
      ts->anchorLeft = refleft;
    else if(pos.x < page->marginLeft() + 2*yruling)
      ts->anchorLeft = page->marginLeft() + ts->minWordGap;
  }
  else if(ts->label && labelwords.empty())
    ts->anchorPos = 0;
  ts->firstLeft = ts->words.empty() ? ts->anchorLeft : ts->words.front()->left0;

  // content below
  if(!ts->label) {
    ts->tail = new Selection(page, Selection::STROKEDRAW_NORMAL);
    for(Element* s : page->children()) {
      if(page->getLine(s) > last && !s->selection())
        ts->tail->addStroke(s);
    }
    ts->emptyBelow = ts->emptyBelow && ts->tail->count() > 0;
  }

  ts->text = text;
  ts->layout();
  // the caret: nearest position in the line of pos
  int best = 0;
  Dim bestdist = MAX_DIM;
  for(size_t ii = 0; ii < ts->carets.size(); ++ii) {
    Dim d = std::abs(ts->carets[ii].x - pos.x) + (ts->carets[ii].line == tapline ? 0 : 1E6);
    if(place != 0 && !ts->label && ts->carets[ii].line == tapline)
      d = place < 0 ? Dim(ii) : -Dim(ii);  // first or last position in the line
    if(d < bestdist) {
      best = int(ii);
      bestdist = d;
    }
  }
  ts->cursor = best;
  // a tap well beyond the end of a line: spaces up to there, so that typing starts at the tap
  const TextSession::CaretPos c = ts->carets[best];
  bool lineend = size_t(best) + 1 == ts->carets.size() || ts->carets[best+1].line != c.line;
  if(!ts->label && place == 0 && ts->anchorPos < 0 && lineend && pos.x - c.x > 2*yruling) {
    size_t at = byteOffset(text, best);
    Word* before = NULL;
    for(auto& w : ts->words)
      if(w->b <= at) before = w.get();
    int nsp = ts->spacesFor(before && before->ink, false, pos.x - c.x);
    text.insert(at, nsp, ' ');
    int cursor = best + nsp;
    ts->applyText(text, cursor);
    ts->layout();
    ts->cursor = cursor;
  }
  ts->initialText = ts->text;
  ts->initialCursor = ts->cursor;

  textSession = ts;
  textRefresh(false);
  if(app)
    app->textInputBegin(this);
  return true;
}

std::string ScribbleArea::textInitial() const { return textSession ? textSession->initialText : std::string(); }
int ScribbleArea::textInitialCursor() const { return textSession ? textSession->initialCursor : 0; }
std::string ScribbleArea::textCurrent() const { return textSession ? textSession->text : std::string(); }
int ScribbleArea::textCursor() const { return textSession ? textSession->cursor : 0; }

// largest distance between where a word is in the page and where the session places it; 0 unless the
//  text has been changed
Dim ScribbleArea::textLayoutError() const
{
  Dim err = 0;
  if(textSession) {
    const Dim yruling = textSession->page->yruling(true);
    for(auto& w : textSession->words) {
      if(w->original())
        err = std::max(err, std::abs(w->left - w->left0) + std::abs(w->line - w->line0)*yruling);
    }
  }
  return err;
}

// show the session: words (placed again if layout is set), caret; and keep the caret in view
void ScribbleArea::textRefresh(bool layout)
{
  TextSession* ts = textSession;
  Page* page = ts->page;
  if(page->yruling() == 0)
    page->yRuleOffset = ts->yRuleOffset;
  const Dim yruling = page->yruling(true);
  scribbleDoc->updateCurrStroke(ts->extent());
  if(layout)
    ts->layout();
  ts->place();
  scribbleDoc->updateCurrStroke(ts->extent());
  Rect bbox = ts->wordsBBox();
  if(ts->tail && ts->tail->count() > 0)
    bbox.rectUnion(ts->tail->getBBox());
  if(bbox.isValid())
    growPage(bbox, 0, -1, true);

  ts->cursor = std::max(0, std::min(ts->cursor, int(ts->carets.size()) - 1));
  // the selection: the lines it covers, from its first to its last position
  if(ts->selRect.isValid())
    scribbleDoc->updateCurrStroke(ts->selRect);
  ts->selRect = Rect();
  ts->selEnd = std::min(ts->selEnd, int(ts->carets.size()) - 1);
  if(ts->selEnd > ts->selStart) {
    const TextSession::CaretPos& s0 = ts->carets[ts->selStart];
    const TextSession::CaretPos& s1 = ts->carets[ts->selEnd];
    ts->selRect = Rect::ltrb(s0.line == s1.line ? s0.x : 0, page->getYforLine(s0.line),
        s0.line == s1.line ? s1.x : page->width(), page->getYforLine(s1.line) + yruling).pad(2);
    scribbleDoc->updateCurrStroke(ts->selRect);
  }
  const TextSession::CaretPos& c = ts->carets[ts->cursor];
  Dim linetop = page->getYforLine(c.line);
  ts->caretRect = Rect::ltrb(c.x - 1, linetop + 0.12*yruling, c.x + 1, linetop + 0.96*yruling);
  scribbleDoc->updateCurrStroke(Rect(ts->caretRect).pad(2));

  // keep the caret in view; on a tablet, in the part of the view that the keyboard does not cover
  Rect r = dimToScreen(pageDimToDim(ts->caretRect));
  Dim ymax = (PLATFORM_MOBILE ? 0.45 : 1.0) * getViewHeight() - yruling*mScale;
  if(r.bottom > ymax)
    doPan(0, 0.6*ymax - r.bottom);
  else if(r.top < 0)
    doPan(0, yruling*mScale - r.top);
  if(r.right > getViewWidth() || r.left < 0)
    doPan(0.5*getViewWidth() - r.left, 0);
  scribbleDoc->doRefresh();
}

// set the text of the session, the cursor (number of code points before it) and the selected characters
//  [selstart, selend), none if selend <= selstart; returns true if text and cursor were not taken as
//  given: see textCurrent(), textCursor()
bool ScribbleArea::textUpdate(const char* text, int cursor, int selstart, int selend)
{
  TextSession* ts = textSession;
  if(!ts)
    return false;
  bool corrected = false;
  bool textchanged = ts->text != text;
  if(textchanged) {
    if(ts->page->yruling() == 0)
      ts->page->yRuleOffset = ts->yRuleOffset;
    std::string t1(text);
    corrected = ts->applyText(t1, cursor);
  }
  int ncarets = textchanged ? countChars(ts->text, ts->text.size()) + 1 : int(ts->carets.size());
  corrected = corrected || cursor < 0 || cursor >= ncarets;
  ts->cursor = std::max(0, std::min(cursor, ncarets - 1));
  bool sel = !corrected && selstart >= 0 && selend > selstart;
  ts->selStart = sel ? selstart : 0;
  ts->selEnd = sel ? std::min(selend, ncarets - 1) : 0;
  textRefresh(textchanged);
  return corrected;
}

// the selected characters; false if there are none
bool ScribbleArea::textSelection(int* start, int* end) const
{
  if(!textSession || textSession->selEnd <= textSession->selStart)
    return false;
  *start = textSession->selStart;
  *end = textSession->selEnd;
  return true;
}

// Up or down: returns the cursor for the line above (dir = -1) or below (1) the caret.  If that line is
//  not one of the session, the session is ended, one is started there, and -1 is returned
int ScribbleArea::textMoveLine(int dir)
{
  TextSession* ts = textSession;
  if(!ts)
    return -1;
  const Dim yruling = ts->page->yruling(true);
  const TextSession::CaretPos c = ts->carets[ts->cursor];
  int best = -1;
  for(size_t ii = 0; ii < ts->carets.size(); ++ii) {
    if(ts->carets[ii].line != c.line + dir) continue;
    if(best < 0 || std::abs(ts->carets[ii].x - c.x) < std::abs(ts->carets[best].x - c.x))
      best = int(ii);
  }
  if(best >= 0)
    return best;
  Point p(c.x, ts->page->getYforLine(c.line + dir) + yruling/2);
  if(p.y < 0 || p.y > ts->page->height())
    return ts->cursor;
  textEnd(true);
  textBegin(p);
  return -1;
}

// A key at the start of the text of the session (dir = -1) or at its end (1), where the text edit has
//  nothing to do.  The lines beyond are not part of the session, so it is ended and one is started there.
// With remove (Backspace, Delete), a blank line is removed: the one above or below, or the one of the
//  caret, and what is below moves up; without (Left, Right), and if there is no blank line to remove,
//  the caret goes to the end of the line above or the start of the line below.
// Returns false if nothing was done
bool ScribbleArea::textEdgeMove(int dir, bool remove)
{
  TextSession* ts = textSession;
  if(!ts)
    return false;
  Page* page = ts->page;
  const Dim yruling = page->yruling(true);
  const TextSession::CaretPos c = ts->carets[ts->cursor];
  const bool blank = ts->words.empty() && !ts->label;  // the caret is on a blank line
  const Dim left = blank ? c.x : ts->firstLeft;
  const Dim ynext = page->getYforLine(c.line + dir) + yruling/2;
  const bool hasnext = ynext > 0 && ynext < page->height();
  if(remove && !ts->label && (dir < 0 ? ts->emptyAbove : ts->emptyBelow)) {
    // the blank line beyond
    if(dir < 0)
      ts->shift -= 1;
    else
      ts->tailExtra -= 1;
    textRefresh(true);
    const TextSession::CaretPos c1 = ts->carets[ts->cursor];
    textEnd(true);
    return textBegin(Point(c1.x, page->getYforLine(c1.line) + yruling/2), blank ? 0 : dir);
  }
  if(remove && blank && ts->tail && ts->tail->count() > 0 && !(dir < 0 && ts->drawingAbove)) {
    // the blank line of the caret
    if(dir < 0 && !hasnext)
      return false;
    ts->tailExtra -= 1;
    textRefresh(true);
    textEnd(true);
    return dir < 0 ? textBegin(Point(left, ynext), 1) : textBegin(Point(left, ynext - yruling), -1);
  }
  if(!hasnext || (remove && dir > 0))
    return false;
  textEnd(true);
  return textBegin(Point(left, ynext), -dir);
}

// end the session, making its changes in the page as one undo step
void ScribbleArea::textEnd(bool keepinput)
{
  TextSession* ts = textSession;
  if(!ts)
    return;
  textSession = NULL;
  Page* page = ts->page;
  if(page->yruling() == 0)
    page->yRuleOffset = ts->yRuleOffset;
  scribbleDoc->updateCurrStroke(ts->extent());
  if(ts->caretRect.isValid())
    scribbleDoc->updateCurrStroke(Rect(ts->caretRect).pad(2));
  int pagenum = page->getPageNum();
  Rect shownsize = page->rect();

  // page size was changed without an undo item
  PageProperties props = page->getProperties();
  if(props.width != ts->pageSize.width() || props.height != ts->pageSize.height()) {
    props.width = ts->pageSize.width();
    props.height = ts->pageSize.height();
    page->setProperties(&props);
  }
  if(ts->changed()) {
    scribbleDoc->startAction(pagenum);
    ts->old->deleteStrokes();
    Rect bbox;
    for(auto& w : ts->words) {
      if(!w->original()) {
        page->addStroke(w->preview);
        bbox.rectUnion(w->preview->bbox());
        w->preview = NULL;
      }
    }
    ts->flow->commitTransform();
    if(ts->flow->count() > 0)
      bbox.rectUnion(ts->flow->getBBox());
    if(ts->tail && ts->tail->count() > 0) {
      ts->tail->commitTransform();
      bbox.rectUnion(ts->tail->getBBox());
    }
    if(bbox.isValid() && page == currPage)
      growPage(bbox, 0, -1, true);
    scribbleDoc->endAction();
  }
  else {
    // deleting the selections removes the pending transforms
    for(auto& w : ts->words) {
      if(w->preview)
        w->preview->deleteNode();
    }
  }
  delete ts->tail;
  delete ts->flow;
  delete ts->old;
  if(ts->pilcrow)
    ts->pilcrow->deleteNode();
  delete ts;
  if(page->yruling() == 0)
    page->yRuleOffset = 0;
  if(page->rect() != shownsize)
    scribbleDoc->pageSizeChanged();
  uiChanged(UIState::ReleaseEvent);
  if(!keepinput) {
    if(app)
      app->textInputEnd();
    scribbleDoc->doRefresh();
  }
}

// draw the words being typed, the ends of paragraphs and the caret; painter is in page coordinates
void ScribbleArea::textDrawCaret(Painter* painter)
{
  TextSession* ts = textSession;
  if(!ts || ts->page != currPage)
    return;
  const Dim yruling = ts->page->yruling(true);
  // the selected characters: in each line, from the first to the last of their positions
  for(int ii = ts->selStart; ii < ts->selEnd && ts->selEnd < int(ts->carets.size());) {
    const int line = ts->carets[ii].line;
    Dim x0 = ts->carets[ii].x, x1 = x0;
    int jj = ii;
    for(; jj + 1 <= ts->selEnd && ts->carets[jj + 1].line == line; ++jj) {
      x0 = std::min(x0, ts->carets[jj + 1].x);
      x1 = std::max(x1, ts->carets[jj + 1].x);
    }
    if(jj < ts->selEnd)
      x1 += ts->spaceW;  // the end of the line is selected too
    Dim top = ts->page->getYforLine(line);
    painter->fillRect(Rect::ltrb(x0, top + 0.08*yruling, x1, top + yruling), Color(0, 120, 255, 70));
    ii = jj + 1;
  }
  for(auto& w : ts->words) {
    if(w->preview)
      SvgPainter(painter).drawNode(w->preview->node);
  }
  if(!ts->label) {
    if(!ts->pilcrow)
      ts->pilcrow = createTextWord("\xC2\xB6", 0.8*ts->fontSize, Color(160, 160, 160));
    SvgText* node = static_cast<SvgText*>(ts->pilcrow->node);
    for(const TextSession::CaretPos& b : ts->breaks) {
      node->m_x = {b.x + 0.5*ts->spaceW};
      node->m_y = {ts->page->getYforLine(b.line) + (1 - TEXT_BASELINE)*yruling};
      node->invalidate(false);
      SvgPainter(painter).drawNode(node);
    }
  }
  if(ts->caretRect.isValid()) {
    Color c = ts->page->props.color.luma() > 127 ? Color::BLUE : Color::YELLOW;
    painter->fillRect(ts->caretRect, c);
  }
}
