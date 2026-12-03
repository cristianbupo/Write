#include "scribblearea.h"
#include "scribbledoc.h"
#include "scribbleapp.h"

// Typed text
// A typed word is one <text> element (class write-text), sized and placed to fit in a ruled line, so that
//  the ruled tools (select, erase, insert space) and reflow treat it like a handwritten word.  The words
//  typed in one editing session share a run id (attribute __run); a run - the words with the same id that
//  are contiguous in ruled order - is edited as one text box: its words are replaced by the words of the
//  edited text, laid out again from the position of the first one and wrapped at the right edge.
// Content after the run (the rest of its last line and all lines below) is moved the same way as by ruled
//  insert space, by the displacement of the end of the run, so typing in the middle of handwriting pushes
//  the handwriting along and wraps it.
// Nothing is changed in the page until the session ends: the words being replaced are hidden, the new
//  words and the caret are drawn on top of the page, and content after the run has a pending transform.
//  Ending the session makes all changes as a single undo step.

// baseline of a typed word, above the bottom of its line, and font size, both as fraction of y ruling
static const Dim TEXT_BASELINE = 0.2;
static const Dim TEXT_MIN_SIZE = 0.3;
static const Dim TEXT_MAX_SIZE = 0.8;

struct ScribbleArea::TextSession
{
  struct CaretPos { Dim x; int line; };

  Page* page = NULL;
  std::string runId;
  Dim x0 = 0;  // left edge of the first word
  int line0 = 0;  // and its line
  Dim wrapLeft = 0;  // left edge of the lines after the first
  Dim fontSize = 0;
  Dim spaceW = 0;
  Dim minWordGap = 0;
  Color color = Color::BLACK;
  Dim yRuleOffset = 0;
  Rect pageSize;

  Selection* old = NULL;  // words being replaced (hidden)
  Selection* tail = NULL;  // content after the run
  RuledSelector* tailSelector = NULL;
  bool tailOnLine = false;  // some of that content is on the last line of the run
  Dim oldEndX = 0;  // end of the run when the session started
  int oldEndLine = 0;
  bool lineBreak = false;  // content after the run starts a new line

  std::vector<Element*> words;  // the edited words; not in the page
  std::vector<CaretPos> carets;  // caret position before each codepoint, and after the last
  std::string text;
  std::string initialText;
  int cursor = 0;
  int initialCursor = 0;
  Dim endX = 0;
  int endLine = 0;
  Rect caretRect;

  Dim rightLimit(int line) const;
  Rect wordsBBox() const;
  void clearWords();
  void layout();
  void moveTail(Dim minWordSep, bool reflow);
};

static bool isTextSpace(char c) { return (unsigned char)(c) <= ' '; }

static Element* createTextWord(const std::string& word, Dim fontsize, Color color, const std::string& runid)
{
  SvgText* node = new SvgText();
  node->addText(word.c_str());
  node->addClass(Element::TEXT_WORD_CLASS);
  // a generic family, so the file shows a sensible font elsewhere; here it falls back to the default font
  node->setAttribute("font-family", "sans-serif");
  node->setAttribute("font-size", fstring("%.4g", fontsize).c_str());
  setSvgFillColor(node, color);
  node->setAttr(Element::TEXT_RUN_ATTR, runid.c_str());
  return new Element(node);
}

// horizontal extent and glyph positions of a word, with its origin at x = 0
static std::vector<GlyphPosition> measureTextWord(Element* w, Dim* left, Dim* right)
{
  std::vector<GlyphPosition> pos = SvgDocument::sharedBoundsCalc->glyphPositions(static_cast<SvgText*>(w->node));
  *left = 0;
  *right = 0;
  for(size_t ii = 0; ii < pos.size(); ++ii) {
    *left = ii > 0 ? std::min(*left, Dim(pos[ii].left)) : Dim(pos[ii].left);
    *right = ii > 0 ? std::max(*right, Dim(pos[ii].right)) : Dim(pos[ii].right);
  }
  return pos;
}

static void setPendingOffset(Element* s, Point offset)
{
  Point old(s->pendingTransform().xoffset(), s->pendingTransform().yoffset());
  if(!approxEq(offset, old, 0.01))
    s->applyTransform(ScribbleTransform().translate(offset - old));
}

Dim ScribbleArea::TextSession::rightLimit(int line) const
{
  if(tailSelector && line >= 0 && line < int(tailSelector->rstops.size()))
    return tailSelector->rstops[line] - 0.5*minWordGap;
  return page->width() - 0.5*minWordGap;
}

Rect ScribbleArea::TextSession::wordsBBox() const
{
  Rect r;
  for(Element* w : words)
    r.rectUnion(w->bbox());
  return r;
}

void ScribbleArea::TextSession::clearWords()
{
  for(Element* w : words)
    w->deleteNode();
  words.clear();
}

// make the words of `text`, wrapping at the right edge, and the caret positions
void ScribbleArea::TextSession::layout()
{
  const Dim yruling = page->yruling(true);
  clearWords();
  carets.clear();
  Dim x = x0;
  Dim space = 0;  // spaces since the previous word
  int line = line0;
  bool linestart = true;
  size_t ii = 0;
  while(ii < text.size()) {
    if(isTextSpace(text[ii])) {
      carets.push_back({x + space, line});
      space += spaceW;
      ++ii;
      continue;
    }
    size_t jj = ii;
    while(jj < text.size() && !isTextSpace(text[jj])) ++jj;
    std::string word = text.substr(ii, jj - ii);
    Element* w = createTextWord(word, fontSize, color, runId);
    SvgText* node = static_cast<SvgText*>(w->node);
    node->m_x = {0};
    node->m_y = {0};
    Dim left, right;
    std::vector<GlyphPosition> glyphs = measureTextWord(w, &left, &right);
    Dim wx = x + space;
    // spaces before a word that wraps are dropped; a word wider than the line is left to overflow
    if(!linestart && wx + (right - left) > rightLimit(line)) {
      ++line;
      wx = wrapLeft;
    }
    node->m_x = {wx - left};
    node->m_y = {page->getYforLine(line + 1) - TEXT_BASELINE*yruling};
    node->invalidate(false);
    // a word belongs to the line it was placed on, whatever the shape of its glyphs
    w->setCom(Point(wx + (right - left)/2, page->getYforLine(line) + yruling/2));
    size_t gg = 0;
    for(size_t kk = 0; kk < word.size(); ++kk) {
      if((word[kk] & 0xC0) == 0x80) continue;  // not the first byte of a codepoint
      while(gg < glyphs.size() && glyphs[gg].idx < kk) ++gg;
      carets.push_back({wx - left + (gg < glyphs.size() ? Dim(glyphs[gg].x) : right), line});
    }
    words.push_back(w);
    x = wx + (right - left);
    space = 0;
    linestart = false;
    ii = jj;
  }
  endX = x + space;
  endLine = line;
  carets.push_back({endX, endLine});
}

// move content after the run by the displacement of the end of the run
void ScribbleArea::TextSession::moveTail(Dim minWordSep, bool reflow)
{
  if(!tail || tail->count() == 0)
    return;
  Dim dx = tailOnLine ? (lineBreak ? wrapLeft : endX) - oldEndX : 0;
  int dline = endLine + (lineBreak ? 1 : 0) - oldEndLine;
  if(dx != 0 && reflow) {
    tail->reflowStrokes(dx, dline, minWordSep);
    return;
  }
  // as ruled insert space: dx for the first line only
  Dim dy = dline * page->yruling(true);
  for(Element* s : tail->strokes) {
    int line = page->getLine(s->com().y - s->pendingTransform().yoffset());
    setPendingOffset(s, Point(line == oldEndLine ? dx : 0, dy));
  }
  tail->invalidateBBox();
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

// start typing at pos: in the typed run there, if there is one; else in a new run
bool ScribbleArea::textBegin(Point pos, const char* inittext)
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
  // on an unruled page, lines are defined for the session: here, centered on pos
  if(page->yruling() == 0)
    page->yRuleOffset = fmod(pos.y - yruling/2, yruling);

  bool after = false;
  // inittext: pos is the exact position of a new run
  Element* hit = inittext ? NULL : textWordAt(pos, &after);
  std::vector<Element*> run;
  if(hit) {
    if(page->yruling() == 0) {
      // lines defined by the word instead
      Dim linetop = hit->com().y - yruling/2;
      page->yRuleOffset = linetop - yruling*floor(linetop/yruling);
    }
    std::vector<Element*> all;
    for(Element* s : page->children())
      all.push_back(s);
    std::stable_sort(all.begin(), all.end(), page->cmpRuled());
    size_t idx = std::find(all.begin(), all.end(), hit) - all.begin();
    std::string runid = hit->textRunId();
    size_t first = idx, last = idx;
    if(!runid.empty()) {
      while(first > 0 && all[first-1]->isTextWord() && runid == all[first-1]->textRunId()) --first;
      while(last + 1 < all.size() && all[last+1]->isTextWord() && runid == all[last+1]->textRunId()) ++last;
    }
    run.assign(all.begin() + first, all.begin() + last + 1);
    ts->runId = runid.empty() ? randomStr(8) : runid;
  }

  if(!run.empty()) {
    Element* w0 = run.front();
    Dim scale = w0->node->hasTransform() ? w0->node->getTransform().avgScale() : 1;
    ts->fontSize = scale * w0->node->getFloatAttr("font-size", 0.6*yruling);
    ts->spaceW = Element::TEXT_SPACE_EM * ts->fontSize;
    ts->color = w0->node->getColorAttr("fill", Color::BLACK);
    ts->x0 = w0->bbox().left;
    ts->line0 = page->getLine(w0);
    ts->oldEndX = run.back()->bbox().right;
    ts->oldEndLine = page->getLine(run.back());
    ts->old = new Selection(page, Selection::STROKEDRAW_NONE);
    // text of the run, with the number of spaces that fits each gap, and the cursor
    Element* prev = NULL;
    for(Element* w : run) {
      if(prev) {
        Dim gap = w->bbox().left - prev->bbox().right;
        int nsp = page->getLine(w) == page->getLine(prev) ? int(gap/ts->spaceW + 0.5) : 1;
        ts->initialText.append(std::max(1, nsp), ' ');
      }
      std::string word = static_cast<SvgText*>(w->node)->text();
      if(w == hit) {
        int nchars = 0;
        for(char c : ts->initialText)
          if((c & 0xC0) != 0x80) ++nchars;
        int wordchars = 0;
        for(char c : word)
          if((c & 0xC0) != 0x80) ++wordchars;
        if(after)
          nchars += wordchars;
        else {
          // caret at the glyph boundary nearest to pos
          Rect b = w->bbox();
          Dim frac = b.width() > 0 ? (pos.x - b.left)/b.width() : 0;
          nchars += std::max(0, std::min(wordchars, int(frac*wordchars + 0.5)));
        }
        ts->initialCursor = nchars;
      }
      ts->initialText.append(word);
      prev = w;
    }
    for(Element* w : run)
      ts->old->addStroke(w);
  }
  else {
    ts->runId = randomStr(8);
    ts->fontSize = yruling * std::max(TEXT_MIN_SIZE, std::min(Dim(cfg->Float("textSize", 0.6f)), TEXT_MAX_SIZE));
    ts->spaceW = Element::TEXT_SPACE_EM * ts->fontSize;
    ts->color = currPen()->color.opaque();
    ts->x0 = pos.x;
    ts->line0 = page->getLine(pos.y);
    if(inittext) {
      ts->initialText = inittext;
      ts->lineBreak = false;
    }
    else {
      // on an empty line, align with the lines above, or start at the margin
      bool lineempty = true;
      Dim refleft = NaN;
      int refline = INT_MIN;
      for(Element* s : page->children()) {
        if(s->isBookmark()) continue;
        int line = page->getLine(s);
        if(line == ts->line0)
          lineempty = false;
        else if(line < ts->line0 && line >= ts->line0 - 4 && line >= refline) {
          refleft = line > refline || std::isnan(refleft) ? s->bbox().left : std::min(refleft, s->bbox().left);
          refline = line;
        }
      }
      if(lineempty && !std::isnan(refleft) && std::abs(pos.x - refleft) < 2*yruling)
        ts->x0 = refleft;
      else if(lineempty && pos.x < page->marginLeft() + 2*yruling)
        ts->x0 = page->marginLeft() + ts->minWordGap;
    }
    ts->oldEndX = ts->x0;
    ts->oldEndLine = ts->line0;
  }

  // lines after the first start where the line of the run starts, or where the run does
  ts->wrapLeft = ts->x0;
  bool multiline = false;
  for(Element* w : run) {
    if(page->getLine(w) > ts->line0) {
      ts->wrapLeft = multiline ? std::min(ts->wrapLeft, w->bbox().left) : w->bbox().left;
      multiline = true;
    }
  }
  if(!multiline) {
    for(Element* s : page->children()) {
      if(!s->isBookmark() && !(ts->old && s->isSelected(ts->old)) && page->getLine(s) == ts->line0)
        ts->wrapLeft = std::min(ts->wrapLeft, s->bbox().left);
    }
    if(ts->x0 >= page->marginLeft())
      ts->wrapLeft = std::max(ts->wrapLeft, page->marginLeft());
  }

  // content after the run; a small tolerance so that content placed exactly at the end is included
  ts->tail = new Selection(page, Selection::STROKEDRAW_NORMAL);
  ts->tailSelector = new RuledSelector(ts->tail, selColMode);
  ts->tailSelector->selectRuledAfter(ts->oldEndX - 0.01, ts->oldEndLine);
  ts->tailOnLine = ts->tail->sortRuled() == ts->oldEndLine;

  ts->yRuleOffset = page->yRuleOffset;
  ts->text = ts->initialText;
  ts->cursor = ts->initialCursor;
  textSession = ts;
  textUpdate(ts->text.c_str(), ts->cursor);
  if(app)
    app->textInputBegin(this);
  return true;
}

std::string ScribbleArea::textInitial() const
{
  return textSession ? textSession->initialText : std::string();
}

int ScribbleArea::textInitialCursor() const
{
  return textSession ? textSession->initialCursor : 0;
}

// set the text of the session and the cursor (number of codepoints before it)
void ScribbleArea::textUpdate(const char* text, int cursor)
{
  TextSession* ts = textSession;
  if(!ts)
    return;
  Page* page = ts->page;
  if(page->yruling() == 0)
    page->yRuleOffset = ts->yRuleOffset;
  const Dim yruling = page->yruling(true);
  bool textchanged = ts->words.empty() || ts->text != text;
  if(textchanged) {
    scribbleDoc->updateCurrStroke(ts->wordsBBox());
    ts->text = text;
    ts->layout();
    scribbleDoc->updateCurrStroke(ts->wordsBBox());
    ts->moveTail(reflowWordSep, cfg->Bool("reflow"));
    Rect bbox = ts->wordsBBox();
    if(ts->tail->count() > 0)
      bbox.rectUnion(ts->tail->getBBox());
    if(bbox.isValid())
      growPage(bbox, 0, -1, true);
  }
  ts->cursor = std::max(0, std::min(cursor, int(ts->carets.size()) - 1));
  const TextSession::CaretPos& c = ts->carets[ts->cursor];
  if(ts->caretRect.isValid())
    scribbleDoc->updateCurrStroke(Rect(ts->caretRect).pad(2));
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

// Enter: content after the cursor starts a new line, in a new run
void ScribbleArea::textNewLine(const char* text, int cursor)
{
  TextSession* ts = textSession;
  if(!ts)
    return;
  // split text at cursor
  std::string s(text);
  size_t pos = 0;
  for(int nchars = 0; pos < s.size(); ++pos) {
    if((s[pos] & 0xC0) != 0x80 && nchars++ == cursor) break;
  }
  std::string rest = s.substr(pos);
  size_t trim = rest.find_first_not_of(' ');
  rest = trim == std::string::npos ? std::string() : rest.substr(trim);
  ts->lineBreak = true;
  textUpdate(s.substr(0, pos).c_str(), cursor);
  Point next(ts->wrapLeft, ts->page->getYforLine(ts->endLine + 1) + ts->page->yruling(true)/2);
  textEnd(true);
  textBegin(next, rest.c_str());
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
  scribbleDoc->updateCurrStroke(ts->wordsBBox());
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
  if(ts->text != ts->initialText || ts->lineBreak) {
    scribbleDoc->startAction(pagenum);
    if(ts->old)
      ts->old->deleteStrokes();
    Rect bbox;
    for(Element* w : ts->words) {
      page->addStroke(w);
      bbox.rectUnion(w->bbox());
    }
    ts->words.clear();
    if(ts->tail->count() > 0) {
      ts->tail->commitTransform();
      bbox.rectUnion(ts->tail->getBBox());
    }
    if(bbox.isValid() && page == currPage)
      growPage(bbox, 0, -1, true);
    scribbleDoc->endAction();
  }
  else {
    for(Element* s : ts->tail->strokes)
      setPendingOffset(s, Point(0, 0));
    ts->clearWords();
  }
  delete ts->tail;  // deletes its selector
  delete ts->old;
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

// draw the words being typed and the caret; painter is in page coordinates
void ScribbleArea::textDrawCaret(Painter* painter)
{
  TextSession* ts = textSession;
  if(!ts || ts->page != currPage)
    return;
  for(Element* w : ts->words)
    SvgPainter(painter).drawNode(w->node);
  if(ts->caretRect.isValid()) {
    Color c = ts->page->props.color.luma() > 127 ? Color::BLUE : Color::YELLOW;
    painter->fillRect(ts->caretRect, c);
  }
}
