#include <algorithm>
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
    // handwritten and pasted: its strokes (elems) are copies that are not in the page until the end
    bool fresh = false;

    bool original() const { return !elems.empty(); }
  };

  Page* page = NULL;
  // The region of the session: a box, or the page.  It sets the left and right limits of the text and
  //  which elements are read; the lines are those of the page in both cases
  Element* box = NULL;
  Rect boxRect;  // of the box, when the session started
  int boxTop = 0, boxBottom = 0;  // its first and last line
  int boxBottom0 = 0;  // its last line when the session started
  Dim regionRight = 0;  // right edge of the box
  Dim widen = 0;  // by which the box has to get wider to hold a word that cannot wrap
  // A box that is being resized: the session lays its text out again for the rectangle that is dragged.
  //  There is no caret and nothing is typed
  bool refit = false;
  Rect target;  // the rectangle that is dragged
  Dim leftShift = 0;  // move of its left edge
  bool inAction = false;  // the undo step is opened and closed by the caller
  bool dropped = false;  // nothing is to be changed in the page
  // Handwritten words and the text.  Those taken out of the text are kept, for undo to put them back;
  //  those that are pasted wait here for their marks, in order.  Undo and redo say which word each mark
  //  of the text they set stands for (inkOrder)
  std::vector<std::unique_ptr<Word>> removedInk;
  std::vector<std::unique_ptr<Word>> pasteInk;
  bool hasInkOrder = false;
  std::vector<int> inkOrder;
  void restore(Word* w);
  void unpaste();
  void dropUnused();
  int tailLast = 0;  // last line of the content below the lines read
  int grow = 0;  // lines by which the box has to grow to hold its content
  Selection* under = NULL;  // what lies under the box in the page: moves down as the box grows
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

  Dim rightLimit() const { return label ? MAX_DIM : (box ? regionRight : page->width()) - 0.5*minWordGap; }
  Rect grownBox() const;
  // x for a point of the region: the caret can be beyond the edge of a box (spaces at the end of a line)
  Dim regionX(Dim x) const { return box ? std::max(boxRect.left + 1, std::min(x, boxRect.right - 1)) : x; }
  Dim gapFor(bool aink, bool bink, int nsp) const;
  int spacesFor(bool aink, bool bink, Dim gap) const;
  void measure(Word* w, Element* el, Dim width);
  std::unique_ptr<Word> newTyped(const std::string& s);
  void discard(Word* w);
  bool applyText(std::string& t1, int& cursor);
  void layout();
  Dim layoutLines(Dim rlimit);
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

// The boxes of a page.  Nothing links an element to a box: it belongs to the smallest box that contains
//  its center
struct PageBoxes
{
  std::vector<std::pair<Element*, Rect>> boxes;

  PageBoxes(Page* page)
  {
    for(Element* s : page->children())
      if(s->isBox()) boxes.push_back({s, s->boxRect()});
  }
  Element* at(Point p) const
  {
    Element* best = NULL;
    Dim area = MAX_DIM;
    for(auto& b : boxes) {
      if(b.second.contains(p) && b.second.width()*b.second.height() < area) {
        best = b.first;
        area = b.second.width()*b.second.height();
      }
    }
    return best;
  }
  Element* of(Element* s) const { return boxes.empty() || s->isBox() ? NULL : at(s->com()); }
  Rect rect(Element* box) const
  {
    for(auto& b : boxes)
      if(b.first == box) return b.second;
    return Rect();
  }
};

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
    if(w->fresh) continue;
    flow->removeStroke(s);
    old->addStroke(s);
  }
  if(w->preview)
    w->preview->deleteNode();
  w->preview = NULL;
}

// a handwritten word that was taken out of the text is in it again
void ScribbleArea::TextSession::restore(Word* w)
{
  if(w->fresh)
    return;
  for(Element* s : w->elems) {
    old->removeStroke(s);
    flow->addStroke(s);
  }
}

// pasted words that no mark came for are not waiting any longer
void ScribbleArea::TextSession::unpaste()
{
  for(auto& w : pasteInk)
    removedInk.push_back(std::move(w));
  pasteInk.clear();
}

// the copies of strokes that did not get in the text
void ScribbleArea::TextSession::dropUnused()
{
  for(auto* list : {&removedInk, &pasteInk}) {
    for(auto& w : *list) {
      if(!w->fresh) continue;
      for(Element* s : w->elems)
        s->deleteNode();
    }
    list->clear();
  }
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

  // A mark that is inserted stands for a handwritten word that is pasted, or for one that was taken out
  //  of the text and that undo or redo puts back.  A mark with no word to stand for is taken out
  std::vector<std::unique_ptr<Word>> inserted;
  size_t nth = 0;  // marks before it in the text
  for(size_t ii = 0; ii + TEXT_MARK_LEN <= pfx; ++ii)
    if(isMarkAt(t1, ii)) ++nth;
  size_t pasted = 0;
  for(size_t ii = pfx; ii + TEXT_MARK_LEN <= t1.size() - sfx;) {
    if(!isMarkAt(t1, ii)) { ++ii; continue; }
    std::unique_ptr<Word> w;
    if(hasInkOrder) {
      const int id = nth < inkOrder.size() ? inkOrder[nth] : -1;
      for(auto it = removedInk.begin(); it != removedInk.end(); ++it) {
        if((*it)->id != id) continue;
        w = std::move(*it);
        removedInk.erase(it);
        break;
      }
    }
    else if(pasted < pasteInk.size())
      w = std::move(pasteInk[pasted++]);
    if(w) {
      inserted.push_back(std::move(w));
      ++nth;
      ii += TEXT_MARK_LEN;
      continue;
    }
    t1.erase(ii, TEXT_MARK_LEN);
    if(cb > ii) cb -= std::min(TEXT_MARK_LEN, cb - ii);
    corrected = true;
  }
  pasteInk.erase(pasteInk.begin(), pasteInk.begin() + pasted);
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
  size_t nextins = 0;
  for(size_t kk = 0; kk < k0; ++kk)
    next.push_back(std::move(words[kk]));
  for(size_t ii = m0; ii < m1;) {
    size_t jj = ii;
    while(jj < m1 && wordCharAt(t1, jj)) ++jj;
    if(jj == ii) {
      if(!isMarkAt(t1, ii)) { ++ii; continue; }
      if(nextins < inserted.size()) {
        std::unique_ptr<Word> w = std::move(inserted[nextins++]);
        w->a = ii;
        w->b = ii + TEXT_MARK_LEN;
        restore(w.get());
        next.push_back(std::move(w));
      }
      ii += TEXT_MARK_LEN;
      continue;
    }
    std::unique_ptr<Word> w = newTyped(t1.substr(ii, jj - ii));
    w->a = ii;
    w->b = jj;
    next.push_back(std::move(w));
    ii = jj;
  }
  for(size_t kk = k0; kk < k1; ++kk) {
    discard(words[kk].get());
    if(words[kk]->ink)
      removedInk.push_back(std::move(words[kk]));
  }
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

// place the words of the text on lines, and find the caret positions.  A box gets wider for a word that is
//  wider than it, since such a word cannot wrap: a box holds its text
void ScribbleArea::TextSession::layout()
{
  const Dim rlimit0 = rightLimit();
  Dim rlimit = rlimit0;
  for(int pass = 0; pass < 4; ++pass) {
    Dim need = std::min(layoutLines(rlimit), page->width() - 0.5*minWordGap);
    if(!box || label || need <= rlimit + 0.01) break;
    rlimit = need;
  }
  widen = rlimit - rlimit0;
}

// place the words for a right limit; returns the right edge of the widest line of a single word
Dim ScribbleArea::TextSession::layoutLines(Dim rlimit)
{
  Dim need = 0;
  carets.clear();
  breaks.clear();
  size_t pos = 0, ti = 0;
  int line = firstLine + shift;
  Dim curLeft = firstLeft + leftShift;  // left edge of the line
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
      curLeft = w->left0 + leftShift;
    else if(long(p) == anchorPos)
      curLeft = anchorLeft + leftShift;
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
      //  not moved are left alone, even beyond the right edge, unless the box is being resized
      if((refit || !exact) && wx + w->width > rlimit) {
        ++line;
        if(w->first0)
          curLeft = w->left0 + leftShift;
        wx = curLeft;
        exact = w->first0;
        w->wrapped = true;
      }
    }
    if((linestart || w->wrapped) && wx + w->width > rlimit)
      need = std::max(need, wx + w->width);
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
  return need;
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
      setPendingOffset(s, Point(leftShift, dy));
    tail->invalidateBBox();
  }
  // a box grows with its content, by whole lines, and pushes down what is under it: by the lines its
  //  content needs beyond its bottom edge, where that was and where it is dragged to
  if(box) {
    int bottom = endLine;
    if(tail && tail->count() > 0)
      bottom = std::max(bottom, tailLast + endLine - lastLine + tailExtra);
    for(auto& w : words)
      bottom = std::max(bottom, w->line);
    grow = std::max(0, bottom - boxBottom);
    // the outline is drawn by the session while it differs from the one in the page
    const bool hide = refit || grow > 0 || widen > 0;
    if(hide != (Element::HIDDEN_BOX == box)) {
      Element::HIDDEN_BOX = hide ? box : NULL;
      box->node->setDirty(SvgNode::PIXELS_DIRTY);
    }
    const int push = std::max(0, bottom - std::max(boxBottom, boxBottom0));
    for(Element* s : under->strokes)
      setPendingOffset(s, Point(0, push*yruling));
    under->invalidateBBox();
  }
}

// the box of the session as its content needs it
Rect ScribbleArea::TextSession::grownBox() const
{
  Rect r = refit ? target : boxRect;
  r.bottom += grow*page->yruling(true);
  r.right += widen;
  return r;
}

// is there anything to change in the page?
bool ScribbleArea::TextSession::changed() const
{
  if(old->count() > 0)
    return true;
  for(auto& w : words) {
    if(!w->original() || w->fresh || w->line != w->line0 || std::abs(w->left - w->left0) > 0.01)
      return true;
  }
  if(grow > 0 || widen > 0 || (refit && target != boxRect))
    return true;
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
  Rect r = Rect::ltrb(0, page->getYforLine(top) - yruling, right + yruling, page->getYforLine(bottom + 1) + yruling);
  if(box)
    r.rectUnion(grownBox().pad(yruling)).rectUnion(Rect(boxRect).pad(yruling));
  return r;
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
// With refitbox, the session is one that lays the text of that box out again while the box is resized
//  (see textRefitUpdate): its text is read from its first line down, and there is no caret
bool ScribbleArea::textBegin(Point pos, int place, Element* refitbox)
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
  // the region of the session: the box at pos, else the page; a word of another region is not its business
  const PageBoxes boxes(page);
  ts->box = refitbox ? refitbox : boxes.at(pos);
  ts->refit = refitbox != NULL;
  if(hit && (ts->refit || boxes.of(hit) != ts->box))
    hit = NULL;
  if(ts->box) {
    ts->boxRect = boxes.rect(ts->box);
    ts->target = ts->boxRect;
    ts->regionRight = ts->boxRect.right;
  }
  // on an unruled page, lines are defined for the session: from the top of the box; on the page, by the
  //  typed word at pos, else centered on pos
  if(page->yruling() == 0) {
    Dim linetop = ts->box ? ts->boxRect.top : (hit ? hit->com().y : pos.y) - yruling/2;
    page->yRuleOffset = linetop - yruling*floor(linetop/yruling);
  }
  ts->yRuleOffset = page->yRuleOffset;
  int tapline = hit && page->yruling() == 0 ? page->getLine(hit) : page->getLine(pos.y);
  // the lines of a box: those with their middle in it (all of them, for a box made with the box tool)
  int lo = INT_MIN, hi = INT_MAX;
  if(ts->box) {
    lo = page->getLine(ts->boxRect.top + 0.5*yruling);
    hi = page->getLine(ts->boxRect.bottom - 0.5*yruling);
    if(hi < lo)
      lo = hi = page->getLine(ts->boxRect.center().y);
    tapline = std::max(lo, std::min(tapline, hi));
    ts->boxTop = lo;
    ts->boxBottom = hi;
    ts->boxBottom0 = hi;
  }
  // line of an element for what is above and below: an element in a box goes with the box
  auto regionLine = [&](Element* s){
    Element* b = s->isBox() ? s : boxes.of(s);
    return b && b != ts->box ? page->getLine(boxes.rect(b).top + 0.01*yruling) : page->getLine(s);
  };

  // content of each line, and the lines of drawings.  Only what belongs to the region is read; on the
  //  page, the lines of a box are lines of a drawing
  std::map<int, std::vector<Element*>> lines;
  std::set<int> drawing;
  for(Element* s : page->children()) {
    if(s->isBookmark()) continue;
    if(s->isBox()) {
      if(!ts->box) {
        Rect b = boxes.rect(s);
        for(int l = page->getLine(b.top + 0.01*yruling); l <= page->getLine(b.bottom - 0.01*yruling); ++l)
          drawing.insert(l);
      }
      continue;
    }
    if(boxes.of(s) != ts->box) continue;
    const int sline = page->getLine(s);
    if(sline < lo || sline > hi) continue;
    lines[sline].push_back(s);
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

  ts->label = !ts->refit && drawing.count(tapline) > 0;
  int first = tapline, last = tapline;
  if(ts->refit) {
    // from the first line of the box with something in it down to its last, or to a line of a drawing;
    //  blank lines are empty paragraphs.  With no text to lay out, all the content is content below
    first = lo;
    last = lo - 1;
    if(!lines.empty() && !drawing.count(lines.begin()->first)) {
      first = last = lines.begin()->first;
      while(last < lines.rbegin()->first && !drawing.count(last + 1)) ++last;
    }
    else
      ts->tailExtra = -1;
    tapline = first - 1;
  }
  else if(!ts->label) {
    while(first > lo && lines.count(first - 1) && !drawing.count(first - 1)) --first;
    while(last < hi && lines.count(last + 1) && !drawing.count(last + 1)) ++last;
    ts->emptyAbove = first > std::max(lo, 0) && !lines.count(first - 1) && !drawing.count(first - 1);
    ts->emptyBelow = last < hi && !lines.count(last + 1) && !drawing.count(last + 1);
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
    else if(pos.x < (ts->box ? ts->boxRect.left : page->marginLeft()) + 2*yruling)
      ts->anchorLeft = (ts->box ? ts->boxRect.left : page->marginLeft()) + ts->minWordGap;
  }
  else if(ts->label && labelwords.empty())
    ts->anchorPos = 0;
  ts->firstLeft = ts->words.empty() ? ts->anchorLeft : ts->words.front()->left0;

  // content below: of the page, or of the box
  if(!ts->label) {
    ts->tail = new Selection(page, Selection::STROKEDRAW_NORMAL);
    ts->tailLast = last;
    for(Element* s : page->children()) {
      if(ts->box && (s->isBox() || s->isBookmark() || boxes.of(s) != ts->box)) continue;
      if(regionLine(s) > last && !s->selection()) {
        ts->tail->addStroke(s);
        ts->tailLast = std::max(ts->tailLast, page->getLine(s->bbox().bottom - 0.01*yruling));
      }
    }
    ts->emptyBelow = ts->emptyBelow && ts->tail->count() > 0;
  }
  // What a box pushes down when it grows: what is under it in the page, and what is under that.  A box
  //  goes with what is in it, and the words that follow each other on a line go together
  if(ts->box) {
    ts->under = new Selection(page, Selection::STROKEDRAW_NORMAL);
    struct Item { Rect r; std::vector<Element*> els; };
    std::vector<Item> items;
    std::map<Element*, size_t> boxitem;
    std::map<int, std::vector<Element*>> loose;
    for(auto& b : boxes.boxes) {
      if(b.first == ts->box) continue;
      boxitem[b.first] = items.size();
      items.push_back({b.second, {b.first}});
    }
    for(Element* s : page->children()) {
      if(s->isBox() || s->selection()) continue;
      Element* b = boxes.of(s);
      if(b == ts->box) continue;
      if(b)
        items[boxitem[b]].els.push_back(s);
      else if(s->bbox().height() > TEXT_DRAWING_LINES*yruling)
        items.push_back({s->bbox(), {s}});
      else
        loose[page->getLine(s)].push_back(s);
    }
    for(auto& l : loose) {
      std::stable_sort(l.second.begin(), l.second.end(),
          [](Element* a, Element* b){ return a->bbox().left < b->bbox().left; });
      const Dim top = page->getYforLine(l.first);
      Dim right = 0;
      bool start = true;
      for(Element* s : l.second) {
        Rect b = s->bbox();
        if(start || b.left - right > 2*yruling)
          items.push_back({Rect::ltrb(b.left, top, b.right, top + yruling), {}});
        items.back().els.push_back(s);
        items.back().r.right = right = start ? b.right : std::max(right, b.right);
        start = false;
      }
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b){ return a.r.top < b.r.top; });
    std::vector<Rect> pushers = {ts->boxRect};
    for(const Item& it : items) {
      bool pushed = false;
      for(const Rect& p : pushers) {
        if(it.r.top > p.bottom - 0.25*yruling && it.r.right > p.left && it.r.left < p.right) {
          pushed = true;
          break;
        }
      }
      if(!pushed) continue;
      pushers.push_back(it.r);
      for(Element* s : it.els)
        ts->under->addStroke(s);
    }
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
  if(!ts->label && !ts->refit && place == 0 && ts->anchorPos < 0 && lineend && pos.x - c.x > 2*yruling) {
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
  if(app && !ts->refit)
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
  if(ts->box) {
    bbox.rectUnion(ts->grownBox());
    if(ts->under->count() > 0)
      bbox.rectUnion(ts->under->getBBox());
  }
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
  if(ts->refit) {
    scribbleDoc->doRefresh();
    return;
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
  // both are for one change of the text
  ts->hasInkOrder = false;
  ts->inkOrder.clear();
  ts->unpaste();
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
// place in the text of the start (dir < 0) or the end of the line of the caret; -1 if there is no session
int ScribbleArea::textLineEdge(int dir) const
{
  const TextSession* ts = textSession;
  if(!ts || ts->refit)
    return -1;
  const int line = ts->carets[ts->cursor].line;
  int res = ts->cursor;
  while(res + dir >= 0 && res + dir < int(ts->carets.size()) && ts->carets[res + dir].line == line)
    res += dir;
  return res;
}

// extend: a selection is being made, so the caret stays in the text of the session
int ScribbleArea::textMoveLine(int dir, bool extend)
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
  if(extend)
    return dir < 0 ? 0 : int(ts->carets.size()) - 1;
  Point p(ts->regionX(c.x), ts->page->getYforLine(c.line + dir) + yruling/2);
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
  const Dim left = ts->regionX(blank ? c.x : ts->firstLeft);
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
    const Dim x1 = ts->regionX(c1.x);
    textEnd(true);
    return textBegin(Point(x1, page->getYforLine(c1.line) + yruling/2), blank ? 0 : dir);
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

// Handwritten words copied with the text they are in (copy and cut while typing).  Other apps get the
//  typed letters only; here the text is pasted with copies of its handwritten words, as long as the
//  clipboard still holds those letters
struct TextInkClip
{
  std::string plain;  // what the clipboard holds
  std::string text;  // the same with a mark for each handwritten word
  struct Ink { std::vector<Element*> elems; int line0; Dim left0; Dim width; };
  std::vector<Ink> inks;
  ~TextInkClip()
  {
    for(Ink& ink : inks)
      for(Element* s : ink.elems) s->deleteNode();
  }
};
static TextInkClip* textInkClip = NULL;

static Element* cloneStroke(const Element* s)
{
  Element* c = s->cloneNode();
  setPendingOffset(c, Point(0, 0));
  if(c->node->xmlId()[0])
    c->node->setXmlId("");
  return c;
}

// ids of the handwritten words of the text, in order: kept with a state of the text, they tell undo and
//  redo which word to put back for each mark (textInkOrder, before the text is set)
std::vector<int> ScribbleArea::textInkIds() const
{
  std::vector<int> ids;
  if(textSession) {
    for(auto& w : textSession->words)
      if(w->ink) ids.push_back(w->id);
  }
  return ids;
}

void ScribbleArea::textInkOrder(const std::vector<int>* ids)
{
  if(!textSession)
    return;
  textSession->hasInkOrder = ids != NULL;
  textSession->inkOrder = ids ? *ids : std::vector<int>();
}

// the text from start to end (code points) was copied or cut: its handwritten words are kept with it
void ScribbleArea::textInkCopy(int start, int end)
{
  TextSession* ts = textSession;
  if(!ts || end <= start)
    return;
  const size_t a = byteOffset(ts->text, start), b = byteOffset(ts->text, end);
  delete textInkClip;
  textInkClip = NULL;
  TextInkClip* clip = new TextInkClip;
  clip->text = ts->text.substr(a, b - a);
  for(auto& w : ts->words) {
    if(!w->ink || w->a < a || w->b > b) continue;
    TextInkClip::Ink ink = {{}, w->line0, w->left0, w->width};
    for(Element* s : w->elems)
      ink.elems.push_back(cloneStroke(s));
    clip->inks.push_back(ink);
  }
  if(clip->inks.empty()) {
    delete clip;
    return;
  }
  for(size_t ii = 0; ii < clip->text.size();) {
    if(isMarkAt(clip->text, ii)) { ii += TEXT_MARK_LEN; continue; }
    clip->plain += clip->text[ii++];
  }
  textInkClip = clip;
}

// Paste while typing, the clipboard holding cliptext: if that is the text that was copied here with its
//  handwritten words, text is set to it with its marks, and copies of the words wait for them
bool ScribbleArea::textInkPaste(const char* cliptext, std::string* text)
{
  TextSession* ts = textSession;
  if(!ts || ts->refit || !textInkClip)
    return false;
  std::string clip(cliptext ? cliptext : "");
  for(size_t pos; (pos = clip.find('\r')) != std::string::npos;)
    clip.erase(pos, 1);
  if(clip != textInkClip->plain)
    return false;
  ts->unpaste();
  for(const TextInkClip::Ink& ink : textInkClip->inks) {
    std::unique_ptr<TextSession::Word> w(new TextSession::Word);
    w->id = ts->nextId++;
    w->ink = true;
    w->fresh = true;
    for(Element* s : ink.elems)
      w->elems.push_back(cloneStroke(s));
    w->line0 = ink.line0;
    w->left0 = ink.left0;
    w->width = ink.width;
    w->prev0 = -1;
    ts->pasteInk.push_back(std::move(w));
  }
  *text = textInkClip->text;
  return true;
}

// Paste, while typing, of strokes that were copied from a page.  Low enough to be a word of the text,
//  they are one: a copy waits for a mark, and 1 is returned.  Higher, they are a figure that gets lines of
//  its own under the paragraph of the caret: the lines are made in the text, typing ends, the figure is
//  pasted there, selected, and 2 is returned.  0: not for the text (typed words, boxes, a whole page)
int ScribbleArea::textStrokesPaste(Clipboard* clipboard)
{
  TextSession* ts = textSession;
  if(!ts || ts->refit || ts->label || clipboard->count() == 0 || clipboard->content->hasClass("external")
      || clipboard->content->firstChild()->hasClass("write-page"))
    return 0;
  Page* page = ts->page;
  const Dim yruling = page->yruling(true);
  std::vector<Element*> els;
  Rect bbox;
  bool plain = true;
  for(SvgNode* n : clipboard->content->children()) {
    SvgNode* m = n->clone();
    Element* s = m->hasExt() ? static_cast<Element*>(m->ext()) : new Element(m);
    plain = plain && !s->isTextWord() && !s->isBox() && !s->isBookmark();
    els.push_back(cloneStroke(s));
    s->deleteNode();
    bbox.rectUnion(els.back()->bbox());
  }
  const bool word = plain && bbox.isValid() && bbox.height() <= TEXT_DRAWING_LINES*yruling;
  if(!plain || !bbox.isValid() || !word) {
    for(Element* s : els)
      s->deleteNode();
    if(!plain || !bbox.isValid())
      return 0;
    // lines for the figure, after the paragraph of the caret
    const int nlines = std::max(1, int(std::ceil(bbox.height()/yruling - 0.05)));
    size_t at = ts->text.find('\n', byteOffset(ts->text, ts->cursor));
    if(at == std::string::npos)
      at = ts->text.size();
    std::string t1 = ts->text;
    t1.insert(at, nlines, '\n');
    const int cursor = countChars(t1, at) + 1;
    textUpdate(t1.c_str(), cursor);
    ts = textSession;
    const Point corner(ts->carets[ts->cursor].x, page->getYforLine(ts->carets[ts->cursor].line) + 0.1*yruling);
    textEnd();
    doPasteAt(clipboard, pageDimToDim(corner), PasteFlags(PasteCorner | PasteUndoable));
    uiChanged(UIState::Paste);
    scribbleDoc->doRefresh();
    return 2;
  }
  ts->unpaste();
  std::unique_ptr<TextSession::Word> w(new TextSession::Word);
  w->id = ts->nextId++;
  w->ink = true;
  w->fresh = true;
  w->elems = els;
  w->line0 = page->getLine(bbox.center().y);
  w->left0 = bbox.left;
  w->width = bbox.width();
  w->prev0 = -1;
  ts->pasteInk.push_back(std::move(w));
  return 1;
}

// the box of the session, as large as its text needs it; not valid if the session is not in a box
Rect ScribbleArea::textBoxRect() const
{
  return textSession && textSession->box ? textSession->grownBox() : Rect();
}

// A box is resized: lay its text out again for the rectangle r, which is the one being dragged.  The text
//  keeps its place from the top left corner of the box
void ScribbleArea::textRefitUpdate(const Rect& r)
{
  TextSession* ts = textSession;
  if(!ts || !ts->refit)
    return;
  Page* page = ts->page;
  if(page->yruling() == 0)
    page->yRuleOffset = ts->yRuleOffset;
  const Dim yruling = page->yruling(true);
  scribbleDoc->updateCurrStroke(ts->extent());
  ts->target = r;
  ts->regionRight = r.right;
  ts->leftShift = r.left - ts->boxRect.left;
  ts->shift = page->getLine(r.top + 0.5*yruling) - ts->boxTop;
  ts->boxBottom = std::max(page->getLine(r.top + 0.5*yruling), page->getLine(r.bottom - 0.5*yruling));
  textRefresh(true);
}

// end of the resizing: the box and its text are changed in the page (commit), in the undo step that the
//  caller has open, or left as they were
void ScribbleArea::textRefitEnd(bool commit)
{
  TextSession* ts = textSession;
  if(!ts || !ts->refit)
    return;
  ts->inAction = true;
  ts->dropped = !commit;
  textEnd(true);
}

// The typing session is in a box and pos is on one of its handles: the session is ended for the box to be
//  resized, and the box (as it is in the page now) and the edges of the handle are returned.  The place
//  of the caret is kept, for textResume() to go on typing there afterwards
Element* ScribbleArea::textBoxForResize(Point pos, bool touch, int* edges)
{
  TextSession* ts = textSession;
  if(!ts || !ts->box || ts->refit || !Element::SHOW_BOXES)
    return NULL;
  const Rect r = ts->grownBox();
  *edges = boxHandleHit(r, pos, touch);
  if(!*edges)
    return NULL;
  // the word at the caret, or before it
  const size_t cb = byteOffset(ts->text, ts->cursor);
  const TextSession::CaretPos c = ts->carets[ts->cursor];
  TextSession::Word* word = NULL;
  for(auto& w : ts->words)
    if(w->a <= cb) word = w.get();
  textResumeWord = word ? (word->original() ? word->elems.front() : word->preview) : NULL;
  textResumeOffset = word ? Point(c.x - word->left, (c.line - word->line)*ts->page->yruling(true)) : Point(0, 0);
  textResumeCorner = Point(c.x - r.left, ts->page->getYforLine(c.line) - r.top);
  Page* page = ts->page;
  textEnd(true);
  for(Element* s : page->children()) {
    if(s->isBox() && approxEq(s->boxRect(), r, 0.01))
      return s;
  }
  if(app)
    app->textInputEnd();
  return NULL;
}

// go on typing where the caret was before the box was resized
void ScribbleArea::textResume()
{
  const Dim yruling = currPage->yruling(true);
  Point p(NaN, NaN);
  Rect box;
  for(Element* s : currPage->children()) {
    if(s == textResumeWord) {
      // a typed word is placed by its line; a handwritten one by its middle
      Rect b = s->bbox();
      p = Point(b.left, currPage->getYforLine(currPage->getLine(s)) + yruling/2) + textResumeOffset;
    }
    if(s->isBox() && s->boxRect().contains(Point(textResumeBox.x + 1, textResumeBox.y + 1)))
      box = s->boxRect();
  }
  if(p.isNaN() && box.isValid())
    p = Point(box.left + textResumeCorner.x, box.top + textResumeCorner.y + yruling/2);
  textResumeWord = NULL;
  if(p.isNaN() || !textBegin(p)) {
    if(app)
      app->textInputEnd();
  }
}

// Put what was typed in the page, as textEnd() does, and go on typing at the same place: before the
//  document is saved
void ScribbleArea::textCheckpoint()
{
  TextSession* ts = textSession;
  if(!ts || !ts->changed())
    return;
  const Dim yruling = ts->page->yruling(true);
  const TextSession::CaretPos c = ts->carets[ts->cursor];
  const Point p(ts->regionX(c.x), ts->page->getYforLine(c.line) + yruling/2);
  const std::string text = ts->text;
  const int cursor = ts->cursor;
  textEnd(true);
  if(!textBegin(p)) {
    if(app)
      app->textInputEnd();
    return;
  }
  // The text read again from the page has lost what is not in the page: spaces typed at the end of a
  //  line.  If that is the only difference, the text and the caret are as before
  auto nospaces = [](std::string s){ s.erase(std::remove(s.begin(), s.end(), ' '), s.end()); return s; };
  ts = textSession;
  if(nospaces(ts->text) == nospaces(text)) {
    textUpdate(text.c_str(), cursor);
    ts->initialText = ts->text;
    ts->initialCursor = ts->cursor;
    if(app)
      app->textInputBegin(this);
  }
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
  if(ts->box && Element::HIDDEN_BOX == ts->box) {
    Element::HIDDEN_BOX = NULL;
    ts->box->node->setDirty(SvgNode::PIXELS_DIRTY);
  }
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
  if(ts->changed() && !ts->dropped) {
    if(!ts->inAction)
      scribbleDoc->startAction(pagenum);
    ts->old->deleteStrokes();
    Rect bbox;
    for(auto& w : ts->words) {
      if(!w->original()) {
        page->addStroke(w->preview);
        bbox.rectUnion(w->preview->bbox());
        w->preview = NULL;
      }
      else if(w->fresh) {
        // pasted strokes, where the text has them
        for(Element* s : w->elems) {
          s->commitTransform();
          page->addStroke(s);
          bbox.rectUnion(s->bbox());
        }
      }
    }
    ts->flow->commitTransform();
    if(ts->flow->count() > 0)
      bbox.rectUnion(ts->flow->getBBox());
    if(ts->tail && ts->tail->count() > 0) {
      ts->tail->commitTransform();
      bbox.rectUnion(ts->tail->getBBox());
    }
    // the box that grew or was resized: a new outline in place of the old one, and what it pushed
    if(ts->box && ts->grownBox() != ts->boxRect) {
      Element* grown = Element::createBox(ts->grownBox(), ts->box);
      page->addStroke(grown, ts->box);
      page->removeStroke(ts->box);
      bbox.rectUnion(grown->bbox());
      if(ts->under->count() > 0) {
        ts->under->commitTransform();
        bbox.rectUnion(ts->under->getBBox());
      }
    }
    if(bbox.isValid() && page == currPage)
      growPage(bbox, 0, -1, true);
    if(!ts->inAction)
      scribbleDoc->endAction();
  }
  else {
    // deleting the selections removes the pending transforms
    for(auto& w : ts->words) {
      if(w->preview)
        w->preview->deleteNode();
      if(w->fresh) {
        for(Element* s : w->elems)
          s->deleteNode();
      }
    }
  }
  ts->dropUnused();
  delete ts->under;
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
  if(ts->refit) {
    if(Element::SHOW_BOXES) {
      Element* outline = Element::createBox(ts->grownBox(), ts->box);
      SvgPainter(painter).drawNode(outline->node);
      outline->deleteNode();
    }
    return;
  }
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
    if(w->fresh) {
      for(Element* s : w->elems)
        SvgPainter(painter).drawNode(s->node);
    }
  }
  // the outline of a box that has grown, in place of the one in the page
  if(ts->box && Element::HIDDEN_BOX == ts->box && Element::SHOW_BOXES) {
    Element* grown = Element::createBox(ts->grownBox(), ts->box);
    SvgPainter(painter).drawNode(grown->node);
    grown->deleteNode();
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
