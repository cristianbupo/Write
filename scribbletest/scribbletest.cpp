#include "scribbletest.h"
#include <fstream>

#include "usvg/svgparser.h"
#include "application.h"
#include "strokebuilder.h"
#include "scribblesync.h"
#include "scribbleapp.h"  // only for sync tests

// Ideally, these tests should be run under valgrind to help check for memory leaks
// renaming out files to refs (Linux):  for i in {0..13}; do mv "test${i}_out.html" "test${i}_ref.html"; done;

// runAll run times (tests 0 - 10):
//  Debian-NDK VM (Qt 4.7 gcc): 440 ms (debug build), 12600 ms (valgrind, 2nd run)
//  Dev-XP VM (Qt 4.8.4, MSVC 2010): 1300 ms (debug), 453 ms (release, standalone)
//  X61T: TBD
// standalone means not started from Qt Creator (so no qDebug output)

// Known sync test issues: 9 (randomStr for bookmark id), 12 (numerical), 14 (numerical)
bool ScribbleTest::exitAfterTest = false;


#ifndef SCRIBBLE_TEST_PATH
#define SCRIBBLE_TEST_PATH "."
#endif

ScribbleTest::ScribbleTest(const std::string& path)
{
  scribbleConfig = new ScribbleConfig();
  scribbleConfig->set("singleFile", true);
  scribbleConfig->set("reduceFileSize", 0);
  // don't use panBorder
  scribbleConfig->set("panFromEdge", false);
  scribbleConfig->set("popupToolbar", false);
  // disable input smoothing
  scribbleConfig->set("inputSmoothing", 0);
  // include thumbnail in test output as a check of rendering
  //  but don't draw page num since fonts are different on different platforms
  scribbleConfig->set("saveThumbnail", 2);
  // don't rely on default page setup
  scribbleConfig->set("pageWidth", 768.0);
  scribbleConfig->set("pageHeight", 1024.0);
  scribbleConfig->set("xRuling", 0.0);
  scribbleConfig->set("yRuling", 40.0);
  scribbleConfig->set("marginLeft", 100.0);
  scribbleConfig->set("ruleColor", Color(Color::BLUE).argb());
  //scribbleConfig->migrateConfig();  // convert xRuling, yRuling, marginLeft to RuleLayer
  // disable DPI detection
  scribbleConfig->set("screenDPI", 150);  //int(ScribbleView::DEFAULT_DPI));
  // disable pen detection (so that mouse input doesn't get disabled)
  scribbleConfig->set("penType", ScribbleInput::DETECTED_PEN);
  //Painter::initPaintSystem();
  scribbleMode = new ScribbleMode(scribbleConfig);
  // NOTE: if you remove or change this, you must find another way to init erase, select, ins space modes!
  scribbleMode->setRuled(true);
  scribbleMode->setMode(MODE_STROKE);
  scribbleDoc = new ScribbleDoc(ScribbleApp::app, scribbleConfig, scribbleMode);
  scribbleArea = new ScribbleArea();
  scribbleDoc->addArea(scribbleArea);
  bookmarkArea = new BookmarkView(scribbleConfig, scribbleDoc);
  //bookmarkArea->setScribbleDoc(scribbleDoc);
  syncSlave = NULL;
  waitForSyncDone = false;
  outPath = path;
  // setup ScribbleArea
  scribbleDoc->newDocument();
  screenRect = Rect::ltwh(0,0,600,800);
  screenImg = new Image(screenRect.width(), screenRect.height());
  screenPaint = new Painter(Painter::PAINT_SW, screenImg);  //| Painter::SRGB_AWARE
  scribbleArea->screenRect = screenRect;
  screenPaint->beginFrame();
  scribbleArea->doPaintEvent(screenPaint);  // ensure that ScribbleView::imgPaint is inited
  screenPaint->endFrame();
  //scribbleArea->setGeometry(Painter::rectToQRect(screenRect));
  swbXML.append_child("swb");
  swbXML.first_child().append_attribute("token").set_value("SCRIBBLE_SYNC_TEST");
  swbXML.first_child().append_attribute("name");
}

ScribbleTest::ScribbleTest(ScribbleDoc* sd, BookmarkView* bv, ScribbleMode* sm)
{
  scribbleDoc = sd;
  scribbleArea = sd->activeArea;
  scribbleMode = sd->scribbleMode;
  bookmarkArea = bv;
  scribbleConfig = NULL;
  screenImg = NULL;
  screenPaint = NULL;
  syncSlave = NULL;
}

ScribbleTest::~ScribbleTest()
{
  if(syncSlave) {
    // ensure disconnect SDL event has been processed before deleting scribbleDoc!
    SDL_Delay(20);
    ScribbleApp::processEvents();
    delete syncSlave;
  }
  if(scribbleConfig) {
    delete screenPaint;
    delete screenImg;
    delete bookmarkArea;
    delete scribbleDoc;
    delete scribbleArea;
    delete scribbleMode;
    delete scribbleConfig;
  }
}

static void distributeTransform(Document* doc)
{
  for(Page* page : doc->pages) {
    for(SvgNode* node : page->contentNode->children()) {
      if(node->type() == SvgNode::PATH && node->hasTransform()) {
        SvgPath* path = static_cast<SvgPath*>(node);
        path->m_path.transform(path->getTransform());
        float w = path->getFloatAttr("stroke-width");
        if(!std::isnan(w))
          path->setAttr<float>("stroke-width", w*path->getTransform().avgScale());
        path->setTransform(Transform2D());
      }
    }
  }
}

void ScribbleTest::startSyncTest(int testnum)
{
  syncTestNum = testnum;
  scribbleDoc->newDocument();
  swbXML.first_child().attribute("name").set_value(fstring("testdoc%d", testnum).c_str());
  scribbleDoc->openSharedDoc(scribbleConfig->String("syncServer"), swbXML.first_child(), false);
  scribbleDoc->scribbleSync->userMessage = [this](std::string msg, int level){ syncSlaveMsg(msg, level); };
  waitForSyncDone = true;
}

void ScribbleTest::checkStrokeMap(ScribbleDoc* doc, const char* msg)
{
  int n = 0;
  for(unsigned int pp = 0; pp < doc->document->pages.size(); pp++)
    n += doc->document->pages[pp]->strokeCount();
  int m = doc->scribbleSync->strokemap.size();
  if(n != m)
    SCRIBBLE_LOG("%s - strokemap count incorrect: %d strokes in document, %d strokes in strokemap", msg, n, m);
}

// wait on disconnect message to save and check slave document and advance to next test
// note that the slave doesn't load any documents
void ScribbleTest::syncSlaveMsg(std::string msg, int level)
{
  if(!StringRef(msg).contains("testuser1 disconnected"))
    return;

  // check strokemap count
  checkStrokeMap(scribbleDoc, "slave (testuser2)");
  distributeTransform(scribbleDoc->document);
  // write output file
  std::string basefile = fstring("%s/test%d", outPath.c_str(), syncTestNum);
  std::string outfile = basefile + "_out.html";
  scribbleDoc->saveDocument(outfile.c_str());
  // compare output to reference; tests of one-file-per-page must handle the svg files themselves
  if(testCompareFiles(outfile.c_str(), (basefile + "_ref.html").c_str(), true))
    scribbleDoc->document->deleteFiles();  //remove(outfile.c_str());
  else
    ++nFailed;
  waitForSyncDone = false;
}

// if svgonly is true, comparison will start from first "<svg" instead of beginning of file
bool ScribbleTest::testCompareFiles(const char* f1, const char* f2, bool svgonly)
{
  std::vector<char> b1;
  std::vector<char> b2;
  readFile(&b1, f1);
  readFile(&b2, f2);
  // fail if either file is missing
  if(b1.empty() || b2.empty())
    return false;
  // convert to null-terminated strings (overwrites last char)
  b1.back() = '\0';
  b2.back() = '\0';
  if(svgonly) {
    char* s1 = strstr(b1.data(), "<svg");
    char* s2 = strstr(b2.data(), "<svg");
    return s1 && s2 && strcmp(s1, s2) == 0;
  }
  return b1.size() == b2.size() && strcmp(b1.data(), b2.data()) == 0;
}

// a bunch of integration tests ... any "*_out.html" files present after test indicate a failure
// TODO: add some tests to capture scribbleArea->imgPaint->image and compare to a ref

void ScribbleTest::runAll(bool runsynctest)
{
  nFailed = 0;
  int nThumbsFailed = 0;
  std::vector<std::string> slFailed;
  void (ScribbleTest::*tests[])() = {
    &ScribbleTest::test0,
    &ScribbleTest::test1,
    &ScribbleTest::test2,
    &ScribbleTest::test3,
    &ScribbleTest::test4,
    &ScribbleTest::test5,
    &ScribbleTest::test6,
    &ScribbleTest::test7,
    &ScribbleTest::test8,
    &ScribbleTest::test9,
    &ScribbleTest::test10,
    &ScribbleTest::test11,
    &ScribbleTest::test12,
    &ScribbleTest::test13,
    &ScribbleTest::test14,
    &ScribbleTest::test15,
    &ScribbleTest::synctest01,
    &ScribbleTest::test17,
    &ScribbleTest::test18,
    &ScribbleTest::test19,
    &ScribbleTest::test20,
    &ScribbleTest::test21,
    &ScribbleTest::test22,
    &ScribbleTest::test23,
    &ScribbleTest::test24
  };
  unsigned int totaltests = sizeof(tests)/sizeof(tests[0]);
  unsigned int synconlytest = 16;  // synctest01 is for sync only

  // create sync slave for sync test
  if(runsynctest) {
    // we are testuser1; slave is testuser2
    scribbleConfig->set("syncUser", "testuser1");
    syncSlave = new ScribbleTest(outPath);
    syncSlave->scribbleConfig->set("syncUser", "testuser2");
    syncSlave->scribbleConfig->set("syncServer", scribbleConfig->String("syncServer"));
    syncSlave->nFailed = 0;
  }

  Dim unitsPerPx = ScribbleView::unitsPerPx;
  ScribbleView::unitsPerPx = 1;
  // these are set in ScribbleApp::loadConfig() ... would be better to pass our scribbleConfig to it
  //RectSelector::HANDLE_SIZE = 4;
  SvgWriter::DEFAULT_SAVE_IMAGE_SCALED = 1;
  Page::BLANK_Y_RULING = scribbleConfig->Float("blankYRuling");  // don't serialize timestamp

  Element::SVG_NO_TIMESTAMP = true;
  SvgWriter::DEFAULT_PATH_DATA_REL = false;
  srandpp(1);  // randomStr now used for bookmark ids
  Timestamp runAllTime = mSecSinceEpoch();
  for(unsigned int ii = 0; true; ii++) {
    std::string basefile = fstring("%s/test%d", outPath.c_str(), ii);
    doCommand(ID_RESETZOOM);
    // enable this to update ref files (saving as *_new.html)
#ifdef REFRESH_REFS
    if(scribbleDoc->openDocument((basefile + "_ref.html").c_str()) == Document::LOAD_OK)
      scribbleDoc->saveDocument((basefile + "_new.html").c_str());
#endif

    scribbleDoc->newDocument();
    // attempt to open input file; fails quietly if not present
    Document::loadresult_t res = scribbleDoc->openDocument((basefile + "_in.html").c_str());
    if(res == Document::LOAD_NONFATAL) {
      scribbleDoc->checkAndClearErrors();
      scribbleDoc->cfg->set("test_loadErrors", true);
    }
    // reset mode
    scribbleMode->setRuled(true);
    scribbleMode->setMode(MODE_STROKE);
    scribbleDoc->app->setPen(ScribblePen(Color::BLACK, 1, ScribblePen::TIP_ROUND));
    scribbleDoc->app->bookmarkColor = Color::BLUE;
    // prevent unintended updates while inspecting:
    scribbleDoc->cfg->set("savePrompt", true);

    if(syncSlave) {
      // wait for slave to finish previous test
      while(syncSlave->waitForSyncDone)
        ScribbleApp::processEvents();
      if(ii >= totaltests) {
        syncSlave->scribbleDoc->newDocument();  // disconnect sync
        break;
      }
      // create whiteboard
      //SCRIBBLE_LOG("\nRUNNING TEST %d\n\n", ii);
      swbXML.first_child().attribute("name").set_value(fstring("testdoc%d", ii).c_str());
      scribbleDoc->openSharedDoc(scribbleConfig->String("syncServer"), swbXML.first_child(), true);
      // wait until we connect
      while(!scribbleDoc->scribbleSync->isSyncActive())
        ScribbleApp::processEvents();
      // connect the slave
      syncSlave->startSyncTest(ii);
      // wait until slave connects
      while(!syncSlave->scribbleDoc->scribbleSync->isSyncActive())
        ScribbleApp::processEvents();
    }
    else if(ii >= totaltests)
      break;
    else if(ii == synconlytest)
      continue;

    // array of pointers to member functions, wow...
    (this->*tests[ii])();

    // when running sync test, slave writes output
    if(syncSlave) {
      // check strokemap count
      checkStrokeMap(scribbleDoc, "master (testuser1)");
      continue;
    }

    // distribute transform to stroke points to match old behavior ... remove this later(?)
    distributeTransform(scribbleDoc->document);
    //screenPaint->beginFrame();
    //bookmarkArea->doPaintEvent(screenPaint);
    //screenPaint->endFrame();
    screenPaint->beginFrame();
    scribbleArea->doPaintEvent(screenPaint);
    screenPaint->endFrame();
    // We haven't looked the png output in ages, so stop generating for now
    //screenImg->save(basefile + "_out.png", "png");
    // include dirtyCount in output file as a check on undo system
    int dirtycount = scribbleDoc->document->dirtyCount;
    for(unsigned int pp = 0; pp < scribbleDoc->document->pages.size(); pp++)
      dirtycount += scribbleDoc->document->pages[pp]->dirtyCount;
    scribbleDoc->cfg->set("test_dirtyCount", dirtycount);
    // write output file
    std::string outfile = basefile + "_out.html";
    if(!scribbleDoc->saveDocument(outfile.c_str()))
      SCRIBBLE_LOG("ScribbleTest: error saving %s", outfile.c_str());
    // compare output to reference; tests of one-file-per-page must handle the svg files themselves
    // we've had so many problems with thumbnails that we will count mismatches of those separately
    if(testCompareFiles(outfile.c_str(), (basefile + "_ref.html").c_str()))
      scribbleDoc->document->deleteFiles();  // remove(outfile.c_str());
    else if(testCompareFiles(outfile.c_str(), (basefile + "_ref.html").c_str(), true)) {
      Image refthumb = ScribbleDoc::extractThumbnail((basefile + "_ref.html").c_str());
      Image outthumb = ScribbleDoc::extractThumbnail(outfile.c_str());
      if(outthumb != refthumb) {  //Application::painter->sRGB() &&  && Application::glRender
        nThumbsFailed++;
        std::ofstream refstrm((basefile + "_ref.png").c_str(), std::ios::binary);
        auto refenc = refthumb.encodePNG();
        refstrm.write((char*)refenc.data(), refenc.size());
        std::ofstream outstrm((basefile + "_out.png").c_str(), std::ios::binary);
        auto outenc = outthumb.encodePNG();
        outstrm.write((char*)outenc.data(), outenc.size());
        std::ofstream diffstrm((basefile + "_diff.png").c_str(), std::ios::binary);
        auto diffenc = outthumb.subtract(refthumb, 10, 0).encodePNG();
        diffstrm.write((char*)diffenc.data(), diffenc.size());
      }
    }
    else {
      slFailed.push_back(std::to_string(ii));
      nFailed++;
    }
  }
  runAllTime = mSecSinceEpoch() - runAllTime;
  // restore global config
  srandpp(mSecSinceEpoch());
  SvgWriter::DEFAULT_PATH_DATA_REL = true;
  Element::SVG_NO_TIMESTAMP = false;
  ScribbleView::unitsPerPx = unitsPerPx;
  ScribbleApp::app->loadConfig();
  if(syncSlave)
    nFailed = syncSlave->nFailed;
  resultStr = fstring("Tests completed in %d ms with %d failed tests (%s) and %d failed thumbnails.",
      int(runAllTime), nFailed, joinStr(slFailed, ", ").c_str(), nThumbsFailed);
  //if(!Application::painter->sRGB() || !Application::glRender)
  //  resultStr += "\nWARNING: ScribbleTest requires GL render and sRGB=1 to get correct thumbnails!";
  if(exitAfterTest) {
    SCRIBBLE_LOG(resultStr.c_str());
    exit(nFailed * 0x100 + nThumbsFailed);
  }
}

void ScribbleTest::performanceTest()
{
  scribbleArea->gotoPos(0, Point(0,0));
  scribbleMode->setMode(MODE_STROKE);
  scribbleDoc->app->setPen(ScribblePen(Color::BLACK, 1, ScribblePen::TIP_FLAT | ScribblePen::WIDTH_PR, 1.0, 2.0));
  scribbleArea->frameCount = 0;
  Timestamp t0 = mSecSinceEpoch();

  // calibration - allocate 64 MB to ensure buffer doesn't fit in cache
  const int bufferSize = 8192*8192;
  Dim* calBuffer = new Dim[8192*8192];
  for(int ii = 0; ii < bufferSize; ++ii)
    calBuffer[ii] = Dim(ii*4 + 5);
  for(int ii = 0; ii < bufferSize; ++ii)
    calBuffer[ii] = sqrt(calBuffer[bufferSize-ii-1]*2.3 + 3.4);
  delete[] calBuffer;

  Timestamp t1 = mSecSinceEpoch();
  int calibrationTime = t1 - t0;
  t0 = t1;

  // draw many strokes
  for(Dim y = 20; y < 800; y += 20) {
    for(Dim x = 20; x < 800; x += 20) {
      ScribbleApp::processEvents();
      s3(x, y);
      scribbleArea->doRefresh();
    }
  }
  t1 = mSecSinceEpoch();
  int drawTime = t1 - t0;
  t0 = t1;
  int drawFrames = scribbleArea->frameCount;
  scribbleArea->frameCount = 0;
  // select them all
  doCommand(ID_SELALL);
  // move them around
  for(int ii = 0; ii < 10; ii++) {
    ScribbleApp::processEvents();
    s3(400, 400);
    scribbleArea->doRefresh();
  }
  t1 = mSecSinceEpoch();
  int moveTime = t1 - t0;
  t0 = t1;
  int moveFrames = scribbleArea->frameCount;
  scribbleArea->frameCount = 0;
  // scroll up and down a bunch
  scribbleMode->setMode(MODE_PAN);
  ie(400, 800, 0, pen, press);
  for(int ii = 0; ii < 2000; ii++) {
    // cleverly generate a triangle wave
    ScribbleApp::processEvents();
    ie(400, 16*ABS((ii % 100) - 50), 0, pen);
    scribbleArea->doRefresh();
  }
  ScribbleApp::processEvents();
  ie(0, 0, 1, pen, release);
  scribbleArea->doRefresh();
  ScribbleApp::processEvents();
  t1 = mSecSinceEpoch();
  int panTime = t1 - t0;
  t0 = t1;
  int panFrames = scribbleArea->frameCount;

  // save, then load file
  std::string outfile = std::string(SCRIBBLE_TEST_PATH) + "/perftest.html";
  scribbleDoc->cfg->set("singleFile", true);
  scribbleDoc->saveDocument(outfile.c_str());
  t1 = mSecSinceEpoch();
  int saveTime = t1 - t0;
  t0 = t1;
  scribbleDoc->openDocument(outfile.c_str());
  t1 = mSecSinceEpoch();
  int loadTime = t1 - t0;
  t0 = t1;
  int fileSize = getFileSize(outfile);
  scribbleDoc->document->deleteFiles();   //remove(outfile.c_str());

  resultStr = fstring(
      "Calibration: %d ms\nDraw: %d frames in %d ms (%f FPS)\nMove: %d frames in %d ms (%f FPS)\nPan: %d frames in %d ms (%f FPS)"
      "\nSave: %d bytes in %d ms\nLoad: %d ms", calibrationTime,
      drawFrames, drawTime, (drawFrames*1000.0)/drawTime, moveFrames, moveTime, (moveFrames*1000.0)/moveTime,
      panFrames, panTime, (panFrames*1000.0)/panTime, fileSize, saveTime, loadTime);
}

// input test; have to use touch since Windows only provides InjectTouchInput (not pen input)
void ScribbleTest::inputTest()
{
  scribbleArea->scribbleInput->singleTouchMode = INPUTMODE_DRAW;
  bool win8ok = false;
  bool injok = true;
#ifdef Q_OS_WIN_XXX
  if(QSysInfo::windowsVersion() > QSysInfo::WV_WINDOWS7) {
    QPoint origin = scribbleArea->mapToGlobal(QPoint(0, 0));
    int x = origin.x();
    int y = origin.y();
    injok = ScribbleInput::injectTouch(x + 150, y + 150, 0.25, press) && injok;
    injok = ScribbleInput::injectTouch(x + 200, y + 200, 0.75) && injok;
    injok = ScribbleInput::injectTouch(x + 250, y + 150, 0.5) && injok;
    injok = ScribbleInput::injectTouch(x + 250, y + 150, 0, release) && injok;
    win8ok = true;
  }
#endif
  if(!win8ok) {
    ie(150, 150, 0.25, INPUTSOURCE_TOUCH, press);
    ie(200, 200, 0.75, INPUTSOURCE_TOUCH);
    ie(250, 150, 0.5, INPUTSOURCE_TOUCH);
    ie(250, 150, 0, INPUTSOURCE_TOUCH, release);
  }
  ie(150, 150, 0.25, INPUTSOURCE_TOUCH, press);
  ie(200, 100, 0.75, INPUTSOURCE_TOUCH);
  ie(250, 150, 0.5, INPUTSOURCE_TOUCH);
  ie(250, 150, 0, INPUTSOURCE_TOUCH, release);
  scribbleArea->scribbleInput->singleTouchMode = INPUTMODE_NONE;
  // this attempted stroke should NOT appear
  ie(150, 200, 0.25, INPUTSOURCE_TOUCH, press);
  ie(200, 150, 0.75, INPUTSOURCE_TOUCH);
  ie(250, 200, 0.5, INPUTSOURCE_TOUCH);
  ie(250, 200, 0, INPUTSOURCE_TOUCH, release);

  resultStr = fstring("A diamond should have been drawn. Windows 8 touch injection OK: %s", (win8ok && injok) ? "true" : "false");
}

// long stroke
void ScribbleTest::s3(Dim xoffset, Dim yoffset)
{
  static const Dim xang[] = {1, 0, -1, 0};
  static const Dim yang[] = {0, -1, 0, 1};
  ie(xoffset, yoffset, 1, pen, press);
  for(int ii = 1; ii <= 100; ii++)
    ie(xoffset + ii*xang[ii % 4]/10.0, yoffset + ii*yang[ii % 4]/10.0, 1, pen);
  ie(0, 0, 1, pen, release);
}

void ScribbleTest::ie(Dim x, Dim y, Dim p, int src, int ev, int mm)
{
  scribbleArea->scribbleInput->doInputEvent(x, y, p, (inputsource_t)src, (inputevent_t)ev, mm, 0);
}

void ScribbleTest::mtinput(inputevent_t ev1, Dim x1, Dim y1, inputevent_t ev2, Dim x2, Dim y2)
{
  InputEvent ievent(INPUTSOURCE_TOUCH, MODEMOD_NONE);
  if(ev1 != INPUTEVENT_NONE)
    ievent.points.push_back(InputPoint(ev1, x1, y1, 1));  // pressure = 1
  if(ev2 != INPUTEVENT_NONE)
    ievent.points.push_back(InputPoint(ev2, x2, y2, 1));
  scribbleArea->scribbleInput->doInputEvent(ievent);
}

// draw a simple stroke
void ScribbleTest::ss(Dim offset)
{
  ie(104.4 + offset, 184.4 + offset, 0, pen, press);
  ie(124.5 + offset, 162.2 + offset, 0, pen);
  ie(131.8 + offset, 167.3 + offset, 0, pen);
  ie(0, 0, 0, pen, release);
}

void ScribbleTest::s1(Dim xoffset, Dim yoffset)
{
  ie(104.4 + xoffset, 184.4 + yoffset, 0, pen, press);
  ie(124.5 + xoffset, 162.2 + yoffset, 0, pen);
  ie(131.8 + xoffset, 167.3 + yoffset, 0, pen);
  ie(0, 0, 0, pen, release);
}

// stroke centered on (0,0)
void ScribbleTest::s2(Dim xoffset, Dim yoffset)
{
  ie(10 + xoffset, -14.8 + yoffset, 0, pen, press);
  ie(-9.9 + xoffset, 0.1 + yoffset, 0, pen);
  ie(9.8 + xoffset, 15.1 + yoffset, 0, pen);
  ie(0, 0, 0, pen, release);
}

// Filled stroke similar to s2
void ScribbleTest::f2(Dim xoffset, Dim yoffset)
{
  ScribblePen oldpen = *scribbleDoc->app->getPen();
  scribbleDoc->app->setPen(ScribblePen(Color::BLACK, 1.2, ScribblePen::TIP_FLAT | ScribblePen::WIDTH_PR, 1.0, 2.0));
  ie(10 + xoffset, -14.8 + yoffset, 0.3, pen, press);
  ie(-9.9 + xoffset, 0.1 + yoffset, 0.7, pen);
  ie(9.8 + xoffset, 15.1 + yoffset, 0.5, pen);
  ie(0, 0, 0, pen, release);
  scribbleDoc->app->setPen(oldpen);
}

// MultiStroke (HyperRef) consisting of two strokes
void ScribbleTest::hr(Dim xoffset, Dim yoffset)
{
  ie(-10.1 + xoffset, -14.8 + yoffset, 0, pen, press);
  ie(9.8 + xoffset, 0.1 + yoffset, 0, pen);
  ie(-9.7 + xoffset, 15.1 + yoffset, 0, pen);
  ie(0, 0, 0, pen, release);

  ie(-10 + 10 + xoffset, -13.8 + yoffset, 0, pen, press);
  ie(9.9 + 10 + xoffset, 0.1 + yoffset, 0, pen);
  ie(-9.8 + 10 + xoffset, 12.4 + yoffset, 0, pen);
  ie(0, 0, 0, pen, release);

  scribbleMode->setMode(MODE_SELECTRECT);
  ie(-12 + xoffset, -17 + yoffset, 0, pen, press);
  ie(xoffset, yoffset, 0, pen);
  ie(22 + xoffset, 17 + yoffset, 0, pen);
  ie(0, 0, 0, pen, release);
  scribbleArea->createHyperRef("http://www.styluslabs.com");
  // have to clear the selection ourselves now
  scribbleArea->clearSelection();
}

void ScribbleTest::s3()
{
  ie(213.000, 51.000, 0.200, 1, 1, 0);
  ie(211.000, 51.000, 0.250, 1, 0, 0);
  ie(210.000, 51.000, 0.320, 1, 0, 0);
  ie(206.000, 52.000, 0.390, 1, 0, 0);
  ie(201.000, 54.000, 0.420, 1, 0, 0);
  ie(194.000, 57.000, 0.450, 1, 0, 0);
  ie(188.000, 60.000, 0.440, 1, 0, 0);
  ie(182.000, 64.000, 0.370, 1, 0, 0);
  ie(179.000, 66.000, 0.390, 1, 0, 0);
  ie(175.000, 68.000, 0.310, 1, 0, 0);
  ie(174.000, 69.000, 0.280, 1, 0, 0);
  ie(173.000, 70.000, 0.220, 1, 0, 0);
  ie(172.000, 71.000, 0.210, 1, 0, 0);
  ie(172.000, 72.000, 0.170, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
  ie(176.000, 46.000, 0.190, 1, 1, 0);
  ie(178.000, 47.000, 0.260, 1, 0, 0);
  ie(181.000, 51.000, 0.330, 1, 0, 0);
  ie(185.000, 56.000, 0.370, 1, 0, 0);
  ie(190.000, 63.000, 0.420, 1, 0, 0);
  ie(194.000, 68.000, 0.390, 1, 0, 0);
  ie(197.000, 72.000, 0.340, 1, 0, 0);
  ie(202.000, 78.000, 0.250, 1, 0, 0);
  ie(203.000, 80.000, 0.280, 1, 0, 0);
  ie(205.000, 82.000, 0.230, 1, 0, 0);
  ie(205.000, 83.000, 0.190, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
}

void ScribbleTest::s4()
{
  ie(217.000, 46.000, 0.200, 1, 1, 0);
  ie(215.000, 46.000, 0.250, 1, 0, 0);
  ie(212.000, 48.000, 0.320, 1, 0, 0);
  ie(209.000, 51.000, 0.390, 1, 0, 0);
  ie(203.000, 55.000, 0.420, 1, 0, 0);
  ie(198.000, 58.000, 0.450, 1, 0, 0);
  ie(192.000, 62.000, 0.440, 1, 0, 0);
  ie(190.000, 63.000, 0.370, 1, 0, 0);
  ie(187.000, 66.000, 0.390, 1, 0, 0);
  ie(184.000, 68.000, 0.310, 1, 0, 0);
  ie(181.000, 71.000, 0.280, 1, 0, 0);
  ie(178.000, 72.000, 0.220, 1, 0, 0);
  ie(174.000, 75.000, 0.210, 1, 0, 0);
  ie(172.000, 76.000, 0.170, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
  ie(179.000, 54.000, 0.200, 1, 1, 0);
  ie(180.000, 54.000, 0.250, 1, 0, 0);
  ie(181.000, 54.000, 0.320, 1, 0, 0);
  ie(182.000, 55.000, 0.390, 1, 0, 0);
  ie(184.000, 58.000, 0.420, 1, 0, 0);
  ie(187.000, 62.000, 0.450, 1, 0, 0);
  ie(192.000, 68.000, 0.440, 1, 0, 0);
  ie(194.000, 71.000, 0.370, 1, 0, 0);
  ie(198.000, 75.000, 0.390, 1, 0, 0);
  ie(201.000, 80.000, 0.310, 1, 0, 0);
  ie(205.000, 82.000, 0.280, 1, 0, 0);
  ie(208.000, 84.000, 0.220, 1, 0, 0);
  ie(210.000, 85.000, 0.210, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
}

void ScribbleTest::test0()
{
  //scribbleArea->gotoPos(0, Point(0,0));
  ie(104.4, 184.4, 0, pen, press);
  ie(124.5, 162.2, 0, pen);
  ie(131.8, 167.3, 0, pen);
  ie(0, 0, 0, pen, release);

  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(14.4, 56.4, 0, pen, press);
  ie(16.5, 85.2, 0, pen);
  ie(16.5, 99.9, 0, pen);
  ie(15.8, 112.3, 0, pen);
  ie(0, 0, 0, pen, release);

  // pinch zoom (will also test rounding to nearest zoom level)
  mtinput(INPUTEVENT_PRESS, 120, 140, INPUTEVENT_NONE, 0, 0);
  mtinput(INPUTEVENT_MOVE, 135, 128, INPUTEVENT_NONE, 0, 0);
  mtinput(INPUTEVENT_MOVE, 132, 125, INPUTEVENT_PRESS, 345, 327);
  mtinput(INPUTEVENT_MOVE, 144, 137, INPUTEVENT_MOVE, 340, 317);
  mtinput(INPUTEVENT_MOVE, 200, 197, INPUTEVENT_MOVE, 290, 295);
  mtinput(INPUTEVENT_MOVE, 208, 204, INPUTEVENT_MOVE, 278, 275);  // zoom step >2 or <0.5 now cancels zoom
  mtinput(INPUTEVENT_MOVE, 216, 210, INPUTEVENT_MOVE, 264, 256);
  mtinput(INPUTEVENT_RELEASE, 216, 210, INPUTEVENT_MOVE, 262, 256);
  mtinput(INPUTEVENT_NONE, 0, 0, INPUTEVENT_MOVE, 260, 254);
  mtinput(INPUTEVENT_NONE, 0, 0, INPUTEVENT_MOVE, 260, 246);
  mtinput(INPUTEVENT_NONE, 0, 0, INPUTEVENT_RELEASE, 260, 246);

  // test cancellation of touch
  mtinput(INPUTEVENT_PRESS, 120, 140, INPUTEVENT_NONE, 0, 0);
  mtinput(INPUTEVENT_MOVE, 135, 128, INPUTEVENT_NONE, 0, 0);
  mtinput(INPUTEVENT_MOVE, 132, 125, INPUTEVENT_PRESS, 345, 327);
  mtinput(INPUTEVENT_MOVE, 144, 137, INPUTEVENT_MOVE, 340, 317);
  // this doesn't do anything - rather the pen input from s2(...) call cancels and starts drawing
  //mtinput(INPUTEVENT_CANCEL, 200, 197, INPUTEVENT_CANCEL, 290, 295);

  // draw something else
  s2(301, 402);
}

// similar to test0, but loads file test1_in.html - a damaged (truncated) file to test error robustness
void ScribbleTest::test1()
{
  ie(104.4, 184.4, 0, pen, press);
  ie(114.5, 172.2, 0, pen);
  ie(121.8, 177.3, 0, pen);
  ie(0, 0, 0, pen, release);

  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(14.4, 56.4, 0, pen, press);
  ie(16.5, 86.2, 0, pen);
  ie(15.8, 113.3, 0, pen);
  ie(0, 0, 0, pen, release);
}

// draw an "X", select and move it, draw another "X"
void ScribbleTest::test2()
{
  ie(104.4, 184.4, 0, 1, 1, 0);
  ie(114.5, 172.2, 0, 1, 0, 0);
  ie(121.8, 177.3, 0, 1, 0, 0);
  ie(0, 0, 0, 1, -1, 0);
  undo();
  s3();
  ie(154.000, 29.000, 0.000, 1, 1, 2);
  ie(154.000, 30.000, 0.000, 1, 0, 0);
  ie(155.000, 30.000, 0.000, 1, 0, 0);
  ie(157.000, 33.000, 0.000, 1, 0, 0);
  ie(160.000, 36.000, 0.000, 1, 0, 0);
  ie(167.000, 46.000, 0.000, 1, 0, 0);
  ie(174.000, 55.000, 0.000, 1, 0, 0);
  ie(188.000, 67.000, 0.000, 1, 0, 0);
  ie(195.000, 76.000, 0.000, 1, 0, 0);
  ie(203.000, 85.000, 0.000, 1, 0, 0);
  ie(212.000, 96.000, 0.000, 1, 0, 0);
  ie(216.000, 102.000, 0.000, 1, 0, 0);
  ie(221.000, 108.000, 0.000, 1, 0, 0);
  ie(224.000, 112.000, 0.000, 1, 0, 0);
  ie(227.000, 115.000, 0.000, 1, 0, 0);
  ie(228.000, 117.000, 0.000, 1, 0, 0);
  ie(229.000, 117.000, 0.000, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
  ie(193.000, 65.000, 0.000, 1, 1, 0);
  ie(194.000, 65.000, 0.000, 1, 0, 0);
  ie(197.000, 68.000, 0.000, 1, 0, 0);
  ie(204.000, 73.000, 0.000, 1, 0, 0);
  ie(214.000, 81.000, 0.000, 1, 0, 0);
  ie(228.000, 90.000, 0.000, 1, 0, 0);
  ie(261.000, 116.000, 0.000, 1, 0, 0);
  ie(294.000, 142.000, 0.000, 1, 0, 0);
  ie(329.000, 166.000, 0.000, 1, 0, 0);
  ie(387.000, 218.000, 0.000, 1, 0, 0);
  ie(425.000, 257.000, 0.000, 1, 0, 0);
  ie(483.000, 315.000, 0.000, 1, 0, 0);
  ie(509.000, 363.000, 0.000, 1, 0, 0);
  ie(544.000, 438.000, 0.000, 1, 0, 0);
  ie(559.000, 476.000, 0.000, 1, 0, 0);
  ie(569.000, 535.000, 0.000, 1, 0, 0);
  ie(569.000, 562.000, 0.000, 1, 0, 0);
  ie(559.000, 602.000, 0.000, 1, 0, 0);
  ie(549.000, 625.000, 0.000, 1, 0, 0);
  ie(534.000, 649.000, 0.000, 1, 0, 0);
  ie(524.000, 663.000, 0.000, 1, 0, 0);
  ie(509.000, 683.000, 0.000, 1, 0, 0);
  ie(502.000, 693.000, 0.000, 1, 0, 0);
  ie(491.000, 707.000, 0.000, 1, 0, 0);
  ie(486.000, 714.000, 0.000, 1, 0, 0);
  ie(483.000, 719.000, 0.000, 1, 0, 0);
  ie(480.000, 723.000, 0.000, 1, 0, 0);
  ie(479.000, 726.000, 0.000, 1, 0, 0);
  ie(478.000, 728.000, 0.000, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
  ie(176.000, 70.000, 0.000, 1, 1, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
  s4();
}

// this test is mainly intended for finding memory leaks (so run it under valgrind)
// also, this test will now fail if undo does not preserve z-order
void ScribbleTest::test3()
{
  ss(0);
  hr(300, 300);
  ss(5);
  doCommand(ID_SELALL);
  doCommand(ID_DELSEL);
  undo();
  undo();
  ss(10);
  ss(15);
  undo();
  ss(20);
  doCommand(ID_SELALL);
  doCommand(ID_COPYSEL);
  doCommand(ID_DELSEL);
  ss(30);
  ss(40);
  doCommand(ID_SELALL);
  doCommand(ID_COPYSEL);
  doCommand(ID_PASTE);
  ss(50);
  undo();
  undo();
  doCommand(ID_PASTE);
  doCommand(ID_DELSEL);
  ss(60);
  undo();
  undo();
  ss(70);
  doCommand(ID_PASTE);
  doCommand(ID_DELSEL);
  undo();
  undo();
  ss(80);
  // none of the tests actually covered pasted strokes - there was a SWB bug
  doCommand(ID_PASTE);
}

// test deletion of page with active selection
void ScribbleTest::test4()
{
  ss(0);
  doCommand(ID_NEXTPAGENEW);
  ss(10);
  ss(20);
  doCommand(ID_SELALL);
  doCommand(ID_COPYSEL);
  doCommand(ID_DELPAGE);
  undo();
  // delete strokes from page, then undo that - added in response to SWB bug
  doCommand(ID_SELALL);
  doCommand(ID_DELSEL);
  undo();

  doCommand(ID_NEXTPAGE);  // make sure we're on second page
  //doCommand(ID_PASTE);
  scribbleMode->setMode(MODE_PAGESEL);
  // tap on page
  ie(300, 400, 0, pen, press);
  ie(301, 399, 0, pen);
  ie(0, 0, 0, pen, release);
  doCommand(ID_CUTSEL);

  doCommand(ID_NEXTSCREEN);  // want to paste after first page
  doCommand(ID_PASTE);
  doCommand(ID_PASTE);
  scribbleArea->gotoPage(0);  // restore view
}

// test setting page properties and growing page
void ScribbleTest::test5()
{
  PageProperties props(600, 800, 30, 30, 30, Color::YELLOW, Color(0, 0, 0xFF, 0x7F));
  ss(0);
  ss(10);
  scribbleDoc->setPageProperties(&props, false, true, false);
  ss(20);
  // add new page
  doCommand(ID_NEXTPAGENEW);
  ss(0);
  // grow new page ... off page strokes can't grow page any more, so delete afterwards!
  ie(104.4, 900, 0, pen, press);
  ie(124.5, 803, 0, pen);
  ie(131.8, 900, 0, pen);
  ie(0, 0, 0, pen, release);
  scribbleArea->recentStrokeSelect();
  doCommand(ID_DELSEL);
  ss(20);
}

// test opening file (test6_in.html) to saved position and lasso selection
void ScribbleTest::test6()
{
  // make a lasso selection
  scribbleMode->setMode(MODE_SELECTLASSO);
  ie(475.000, 199.000, 0.000, 1, 1, 0);
  ie(450.000, 175.000, 0.000, 1, 0, 0);
  ie(329.000, 269.000, 0.000, 1, 0, 0);
  ie(435.000, 386.000, 0.000, 1, 0, 0);
  ie(553.000, 268.000, 0.000, 1, 0, 0);
  ie(516.000, 240.000, 0.000, 1, 0, 0);
  ie(436.000, 317.000, 0.000, 1, 0, 0);
  ie(387.000, 269.000, 0.000, 1, 0, 0);
  ie(452.000, 215.000, 0.000, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);
  // tap selection to switch to ruled mode
  ie(442, 262, 0, pen, press);
  ie(441, 262, 0, pen);
  ie(0, 0, 0, pen, release);
  // now move the selection
  ie(441.000, 263.000, 0.000, 1, 1, 0);
  ie(432.000, 319.000, 0.000, 1, 0, 0);
  ie(431.000, 326.000, 0.000, 1, 0, 0);
  ie(431.000, 342.000, 0.000, 1, 0, 0);
  ie(429.000, 399.000, 0.000, 1, 0, 0);
  ie(429.000, 407.000, 0.000, 1, 0, 0);
  ie(424.000, 454.000, 0.000, 1, 0, 0);
  ie(425.000, 473.000, 0.000, 1, 0, 0);
  ie(429.000, 476.000, 0.000, 1, 0, 0);
  ie(0.000, 0.000, 0.000, 1, -1, 0);

  // tests added for dup sel (and for resaving page containing jpeg image)
  doCommand(ID_NEXTPAGE);
  // ruled select in left margin
  scribbleMode->setMode(MODE_SELECTRULED);
  ie(24, 61, 0, pen, press);
  ie(23, 139, 0, pen);
  ie(0, 0, 0, pen, release);
  doCommand(ID_DUPSEL);
  doCommand(ID_PREVPAGE);
}

// test insert space reflow
void ScribbleTest::test7()
{
  // easier to figure out what's going on if screen space and Dim space are the same
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(700, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  // create 3 lines of "text";  note: width of ss is 27.4
  for(int offset = 15; offset < 500; offset += 139) {
    s1(offset, 0);
    s1(offset + 30, 0);
    s1(offset + 60, 0);
    s1(offset + 90, 0);
  }
  for(int offset = 5; offset < 500; offset += 141) {
    s1(offset, 40);
    s1(offset + 30, 40);
    s1(offset + 60, 40);
    s1(offset + 90, 40);
  }
  for(int offset = 10; offset < 500; offset += 140) {
    s1(offset, 80);
    s1(offset + 30, 80);
    s1(offset + 60, 80);
    s1(offset + 90, 80);
  }
  // insert space on first line
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(102, 180, 0, pen, press);
  ie(200, 180, 0, pen);
  ie(310, 180, 0, pen);
  ie(0, 0, 0, pen, release);

  // insert some more space, then undo
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(102, 180, 0, pen, press);
  ie(200, 180, 0, pen);
  ie(310, 180, 0, pen);
  ie(0, 0, 0, pen, release);
  undo();

  // test non-ruled insert space
  s1(0, 280);
  s1(30, 280);
  s1(60, 280);
  s1(90, 280);
  scribbleMode->setMode(MODE_INSSPACEVERT);
  ie(102, 420, 0, pen, press);
  ie(103, 440, 0, pen);
  ie(105, 470, 0, pen);
  ie(0, 0, 0, pen, release);
}

// test ruled select and moving strokes between pages
void ScribbleTest::test8()
{
  PageProperties props(700, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  // add new page
  s2(400,60);
  doCommand(ID_NEXTPAGENEW);
  scribbleArea->gotoPos(0, Point(0,0));
  doCommand(ID_SELALL);
  doCommand(ID_DELSEL);
  s2(200, 380);
  s2(150, 420);
  s2(200, 420);
  f2(250, 420);
  s2(600, 420);
  s2(200, 460);
  scribbleMode->setMode(MODE_SELECTRULED);
  ie(110, 420, 0, pen, press);
  ie(275, 420, 0, pen);
  ie(350, 420, 0, pen);
  ie(0, 0, 0, pen, release);
  // hack to workaround new behavior that dropping selection outside screen area will not move
  scribbleArea->screenRect = Rect::ltwh(0, 0, 600, 1400);
  // drag selection to second page
  ie(200, 420, 0, pen, press);
  ie(210, 750, 0, pen);
  ie(215, 1300 - 40, 0, pen);  // -40 accounts for change of interpage gap from 60 to 20
  ie(0, 0, 0, pen, release);
  scribbleArea->screenRect = screenRect;
  // put pen down to clear selection
  s2(500, 1300);

  // return to first page and test erasers
  scribbleArea->gotoPos(0, Point(0,0));
  s2(200, 60);
  s2(150, 100);
  s2(200, 100);
  s2(250, 100);
  s2(600, 100);
  s2(200, 140);
  scribbleMode->setMode(MODE_ERASERULED);
  ie(110, 100, 0, pen, press);
  ie(150, 100, 0, pen);
  ie(200, 100, 0, pen);
  ie(250, 130, 0, pen);
  ie(150, 130, 0, pen);
  ie(0, 0, 0, pen, release);
  scribbleMode->setMode(MODE_ERASESTROKE);
  ie(599, 62, 0, pen, press);
  ie(600, 100, 0, pen);
  ie(602, 139, 0, pen);
  ie(0, 0, 0, pen, release);
}

// test ruled mode tools on unruled page
void ScribbleTest::test9()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(700, 800, 0, 0, 0);
  scribbleDoc->setPageProperties(&props, false, true, false);
  // create 4 lines of "text"
  for(int offset = 125; offset < 600; offset += 125) {
    s2(offset, 41);
    s2(offset + 25, 37);
    s2(offset + 50, 42);
    s2(offset + 75, 40);
  }
  for(int offset = 125; offset < 600; offset += 118) {
    s2(offset, 82);
    s2(offset + 25, 79);
    s2(offset + 50, 77);
    s2(offset + 75, 81);
  }
  for(int offset = 115; offset < 600; offset += 121) {
    s2(offset, 118);
    s2(offset + 25, 117);
    s2(offset + 50, 123);
    s2(offset + 75, 120);
  }
  for(int offset = 120; offset < 600; offset += 120) {
    s2(offset, 160);
    s2(offset + 26, 161);
    s2(offset + 53, 157);
    s2(offset + 76, 159);
  }
  // add a bookmark
  scribbleMode->setMode(MODE_BOOKMARK);
  ie(135, 110, 0, pen, press);
  ie(106, 140, 0, pen);
  ie(60, 160, 0, pen);
  ie(0, 0, 0, pen, release);
  // insert space
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(235, 110, 0, pen, press);
  ie(206, 140, 0, pen);
  ie(184, 195, 0, pen);
  ie(0, 0, 0, pen, release);
  // ruled erase
  scribbleMode->setMode(MODE_ERASERULED);
  ie(60, 90, 0, pen, press);
  ie(140, 92, 0, pen);
  ie(200, 87, 0, pen);
  ie(290, 86, 0, pen);
  ie(385, 89, 0, pen);
  ie(0, 0, 0, pen, release);

  // drop a bookmark off page, then undo - added because this used to cause crash on undo
  scribbleMode->setMode(MODE_BOOKMARK);
  ie(50, 50, 0, pen, press);
  ie(20, 20, 0, pen);
  ie(-100, -100, 0, pen);
  ie(0, 0, 0, pen, release);
  undo();
  redo();

  // must refresh bookmarks so that findBookmark will work
  //bookmarkArea->repaintBookmarks();
  screenPaint->beginFrame();  bookmarkArea->doPaintEvent(screenPaint);  screenPaint->endFrame();

  doCommand(ID_NEXTPAGENEW);
  scribbleArea->gotoPos(1, Point(-10,-10));  // account for previous behavior of NEXTPAGE
  // create hyperref, then convert (along with another stroke) to point to bookmark on first page
  hr(150, 100);
  s2(200, 100);
  doCommand(ID_SELALL);
  scribbleArea->createHyperRef(bookmarkArea->findBookmark(scribbleDoc->document, 20));

  // add bookmark to 2nd page ... id should not be serialized for this one
  scribbleMode->setMode(MODE_BOOKMARK);
  ie(135, 150, 0, pen, press);
  ie(106, 180, 0, pen);
  ie(65, 200, 0, pen);
  ie(0, 0, 0, pen, release);

  // return to first page and copy the bookmark - the was crashing before we fixed clone bug with idStr
  doCommand(ID_PREVPAGE);
  doCommand(ID_SELALL);
  doCommand(ID_COPYSEL);
  doCommand(ID_PASTE);
  doCommand(ID_DELSEL);
  // make sure *cut* and paste preserves id
  doCommand(ID_SELALL);
  doCommand(ID_CUTSEL);
  doCommand(ID_PASTE);
  doCommand(ID_NEXTPAGENEW);
}

// test changing properties and ins space ruled with hyperref
void ScribbleTest::test10()
{
  // test creating new doc with different view modes (added because of crash)
  if(!syncSlave) {
    scribbleConfig->set("viewMode", 0);
    scribbleDoc->newDocument();
    scribbleConfig->set("viewMode", 2);
    scribbleDoc->newDocument();
    scribbleConfig->set("viewMode", 1);
    scribbleDoc->newDocument();
  }

  scribbleArea->gotoPos(0, Point(0,0));
  hr(150, 100);
  s2(200, 100);
  f2(250, 100);
  doCommand(ID_SELALL);

  scribbleDoc->activeArea->setStrokeProperties(StrokeProperties(Color::BLUE, -1));
  scribbleDoc->activeArea->setStrokeProperties(StrokeProperties(Color::INVALID_COLOR, 2));
  scribbleDoc->activeArea->setStrokeProperties(StrokeProperties(Color::INVALID_COLOR, 3));
  undo();

  // added due to bug: failed to create undo items for translated multistrokes
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(104, 100, 0, pen, press);
  ie(195, 98, 0, pen);
  ie(244, 103, 0, pen);
  ie(0, 0, 0, pen, release);
  undo();

  // Note pen not longer changed when selection active
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(104, 100, 0, pen, press);
  ie(195, 98, 0, pen);
  ie(298, 103, 0, pen);
  ie(0, 0, 0, pen, release);
}

// test column detection and free erase
void ScribbleTest::test11()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(1200, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  // create 2 columns with 4 lines of "text" each
  for(int col = 0; col < 1000; col += 550) {
    for(int offset = 125; offset < 600; offset += 125) {
      s2(col + offset, 61);
      s2(col + offset + 25, 67);
      s2(col + offset + 50, 62);
      s2(col + offset + 75, 60);
    }
    for(int offset = 130; offset < 600; offset += 119) {
      s2(col + offset, 102);
      s2(col + offset + 25, 99);
      s2(col + offset + 50, 97);
      s2(col + offset + 75, 101);
    }
    for(int offset = 125; offset < 600; offset += 121) {
      s2(col + offset, 138);
      s2(col + offset + 25, 137);
      s2(col + offset + 50, 143);
      s2(col + offset + 75, 140);
    }
    for(int offset = 120; offset < 600; offset += 120) {
      s2(col + offset, 180);
      s2(col + offset + 26, 181);
      s2(col + offset + 53, 177);
      s2(col + offset + 76, 179);
    }
  }
  // need dense points
  //PointDensityFilter::MAX_POINT_DIST = 2;
  // draw column divider - points need to be dense and we've disabled MAX_POINT_DIST
  ie(640, 20, 0, pen, press);
  ie(605, 220, 0, pen);
  ie(0, 0, 0, pen, release);

  // insert space
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(225, 62, 0, pen, press);
  ie(350, 64, 0, pen);
  ie(505, 63, 0, pen);
  ie(0, 0, 0, pen, release);

  // apply free eraser to stroke, filled stroke, hyperref
  // ... also want a stroke which will be broken into > 2 pieces
  ie(140, 420, 0, pen, press);
  ie(145, 340, 0, pen);
  ie(150, 420, 0, pen);
  ie(155, 340, 0, pen);
  ie(160, 420, 0, pen);
  ie(0, 0, 0, pen, release);
  s2(200, 379);
  f2(250, 382);
  hr(300, 381);
  scribbleMode->setMode(MODE_ERASEFREE);
  ie(100, 380, 0, pen, press);
  ie(140, 380, 0, pen);
  ie(200, 380, 0, pen);
  ie(290, 380, 0, pen);
  ie(400, 380, 0, pen);
  ie(0, 0, 0, pen, release);
  //PointDensityFilter::MAX_POINT_DIST = 1000;
}

// test scaling ... test12_in.html includes an image
void ScribbleTest::test12()
{
  // easier to figure out what's going on if screen space and Dim space are the same
  scribbleArea->gotoPos(0, Point(0,0));
  // test added because of crash
  scribbleMode->setMode(MODE_BOOKMARK);
  ie(135, 110, 0, pen, press);
  ie(106, 100, 0, pen);
  ie(60, 60, 0, pen);
  ie(0, 0, 0, pen, release);
  //scribbleDoc->document->drawBookmarks(screenPaint, Rect());
  screenPaint->beginFrame();  bookmarkArea->doPaintEvent(screenPaint);  screenPaint->endFrame();
  undo();
  // back to our regularly scheduled programming...
  s2(200, 179);
  f2(250, 182);
  hr(300, 181);
  doCommand(ID_SELALL);
  // tap the selection to change to move sel free mode (since selectAll no longer ignores moveSelMode) ... nevermind
  //ie(300, 160, 0, pen, press);
  //ie(298, 162, 0, pen);
  //ie(0, 0, 0, pen, release);
  // resize selection
  ie(320, 198, 0, pen, press);
  ie(350, 250, 0, pen);
  ie(450, 300, 0, pen);
  ie(0, 0, 0, pen, release);
  // clear selection
  s2(550, 550);
  doCommand(ID_UNDO);
  doCommand(ID_REDO);
  // apply free eraser to image
  scribbleMode->setMode(MODE_ERASEFREE);
  ie(100, 40, 0, pen, press);
  ie(150, 90, 0, pen);
  ie(200, 140, 0, pen);
  ie(0, 0, 0, pen, release);
}

// test13 - test multiple file documents, since these have been the source of the two data loss bugs found so
//  far in Write
void ScribbleTest::test13()
{
  // setup output path
  std::string sfilename = outPath + u8"/test13_\u4E0B\u5348.html";
  const char* filename = sfilename.c_str();

  // create page 1
  scribbleArea->gotoPos(0, Point(0,0));
  s2(100, 100);
  // create page 2
  doCommand(ID_NEXTPAGENEW);
  scribbleArea->gotoPos(1, Point(-10,-10));  // account for previous behavior of NEXTPAGE
  s2(200, 200);
  // create page 3
  doCommand(ID_NEXTPAGENEW);
  scribbleArea->gotoPos(2, Point(-10,-10));  // account for previous behavior of NEXTPAGE
  s2(300, 300);
  // undo and redo page creation ... added because of a crash
  doCommand(ID_UNDO);
  doCommand(ID_UNDO);
  doCommand(ID_REDO);
  doCommand(ID_REDO);
  // return to page 1
  scribbleArea->gotoPos(0, Point(0,0));
  // save
  if(!syncSlave) {
    //scribbleArea->cfg->set("singleFile", false);
    scribbleDoc->saveDocument(filename, Document::SAVE_MULTIFILE);
    // reopen; only page 1 should be loaded
    scribbleDoc->openDocument(filename);
  }

  // change page properties - apply to all
  PageProperties props(0, 0, 30, 30, 30, Color::YELLOW, Color(0, 0, 0xFF, 0x7F));
  scribbleDoc->setPageProperties(&props, true, false, false);
  // save and reopen
  if(!syncSlave) {
    scribbleDoc->saveDocument(filename);
    scribbleDoc->openDocument(filename);
  }

  // insert a new page after page 1
  doCommand(ID_PAGEAFTER);
  scribbleArea->gotoPos(1, Point(-10,-10));  // account for previous behavior of NEXTPAGE
  s2(150, 150);
  // save and reopen
  if(!syncSlave) {
    scribbleDoc->saveDocument(filename);
    scribbleDoc->openDocument(filename);
  }

  // remove page 3 (formerly page 2)
  doCommand(ID_NEXTPAGENEW);
  doCommand(ID_DELPAGE);
  // save and reopen
  if(!syncSlave) {
    scribbleDoc->saveDocument(filename);
    scribbleDoc->openDocument(filename);
    // load all pages before deleting SVG files
    scribbleDoc->document->ensurePagesLoaded();
    // return to single file config for comparision of file result
    //scribbleArea->cfg->set("singleFile", true);
    // remove SVG files
    scribbleDoc->document->deleteFiles();   //ScribbleDoc::deleteDocument(filename);

    // test other file types
    std::string svgfile = outPath + u8"/test13_\u4E0B\u5348.svg";
    scribbleDoc->saveDocument(svgfile.c_str());
    scribbleDoc->openDocument(svgfile.c_str());
    scribbleDoc->document->ensurePagesLoaded();
    scribbleDoc->document->deleteFiles();   //ScribbleDoc::deleteDocument(svgfile.c_str());

    std::string svgzfile = outPath + u8"/test13_\u4E0B\u5348.svgz";
    scribbleDoc->saveDocument(svgzfile.c_str());
    scribbleDoc->openDocument(svgzfile.c_str());
    scribbleDoc->document->ensurePagesLoaded();
    scribbleDoc->document->deleteFiles();   //ScribbleDoc::deleteDocument(svgzfile.c_str());
  }
}

void ScribbleTest::test14()
{
  scribbleMode->moveSelMode = MODE_MOVESELFREE;  // selectAll no longer ignores moveSelMode
  // easier to figure out what's going on if screen space and Dim space are the same
  scribbleArea->gotoPos(0, Point(0,0));

  s2(200, 179);
  f2(250, 182);
  hr(300, 181);
  doCommand(ID_SELALL);
  // test scale selection with one negative and one positive scale factor
  ie(188, 162, 0, pen, press); // top left corner
  ie(350, 162, 0, pen);
  ie(450, 162, 0, pen);
  ie(0, 0, 0, pen, release);

  // test scale w/ stroke width scaling
  ie(450, 198, 0, pen, press, MODEMOD_PENBTN);
  ie(500, 250, 0, pen, INPUTEVENT_MOVE, MODEMOD_PENBTN);
  ie(550, 300, 0, pen, INPUTEVENT_MOVE, MODEMOD_PENBTN);
  ie(0, 0, 0, pen, release);

  // test rotation
  ie(435, 140, 0, pen, press);
  ie(460, 160, 0, pen);
  ie(490, 190, 0, pen);
  ie(0, 0, 0, pen, release);

  // why not...
  doCommand(ID_UNDO);
  doCommand(ID_REDO);

  // test smoothing and simplification
  scribbleDoc->app->setPen(ScribblePen(Color::BLACK, 1.2, ScribblePen::TIP_FLAT | ScribblePen::WIDTH_PR, 1.0, 2.0));
  scribbleDoc->cfg->set("inputSimplify", 4);
  s3();
  scribbleDoc->cfg->set("inputSmoothing", 4);
  s4();
  scribbleDoc->cfg->set("inputSmoothing", 0);
  scribbleDoc->cfg->set("inputSimplify", 0);
}

// add snap to grid and line drawing tests too!
void ScribbleTest::test15()
{
  // switch to relative path data
  SvgWriter::DEFAULT_PATH_DATA_REL = true;

  scribbleArea->gotoPos(0, Point(0,0));
  s2(200, 179);
  f2(250, 182);
  hr(300, 181);

  // make sure realToStr doesn't write "-0"
  ie(400, 180, 0, pen, press);
  ie(410, 180.0004, 0, pen);
  ie(420, 180, 0, pen);
  ie(0, 0, 0, pen, release);

  // test z-order for highlighter (draw under)
  scribbleDoc->app->setPen(ScribblePen(Color::YELLOW, 20, ScribblePen::TIP_CHISEL | ScribblePen::DRAW_UNDER));
  s2(250, 190);
  undo();
  redo();

  s2(310, 180);
  scribbleMode->setMode(MODE_ERASESTROKE);
  ie(300, 180, 0, pen, press);
  ie(300, 180, 0, pen);
  ie(0, 0, 0, pen, release);
  undo();

  // test of reflow that should fail w/ cmpRuled bug (not sorting strokes on line left-to-right)
  scribbleDoc->app->setPen(ScribblePen(Color::BLACK, 1, ScribblePen::TIP_ROUND));
  for(int offset = 15; offset < 500; offset += 139) {
    s1(offset + 60, 120);
    s1(offset + 90, 120);
    s1(offset, 120);
    s1(offset + 30, 120);
  }
  // insert space
  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(102, 300, 0, pen, press);
  ie(200, 300, 0, pen);
  ie(310, 300, 0, pen);
  ie(0, 0, 0, pen, release);

  // test erase on negative insert space
  s2(180 + 60, 420);
  s2(180 + 90, 420);
  s2(180,      420);
  s2(180 + 30, 420);

  scribbleMode->setMode(MODE_INSSPACERULED);
  ie(180 + 45, 420, 0, pen, press);
  ie(180, 420, 0, pen);
  ie(140, 420, 0, pen);
  ie(0, 0, 0, pen, release);

  SvgDocument* svgDoc = SvgParser().parseFragment(
      "<g stroke='green' transform='translate(50, 50)'><rect fill='rgba(0, 0, 255, 0.8)' stroke='none' x='0' y='0' width='20' height='20'/>"
      "<path fill='red' d='M10 10 l2 4 1 2 0 3 -1 1 -1 0z'/></g>");
  Clipboard* clip = scribbleDoc->app->importExternalDoc(svgDoc);
  scribbleDoc->app->clipboard.reset(clip);
  scribbleDoc->app->clipboardPage = NULL;

  doCommand(ID_PASTE);
  doCommand(ID_DELSEL);
  undo();
  undo();
  doCommand(ID_PASTE);
}

// typed text

// screen position of a position in the current page (the page is centered in the view)
Point ScribbleTest::toScreen(Point pos)
{
  Point p = scribbleArea->pageDimToDim(pos);
  return scribbleArea->dimToScreen(Rect::ltrb(p.x, p.y, p.x, p.y)).origin();
}

// tap at a position in the current page
void ScribbleTest::tap(Point pos)
{
  Point p = toScreen(pos);
  ie(p.x, p.y, 0, pen, press);
  ie(0, 0, 0, pen, release);
}

// center of the nth typed word with the given text
Point ScribbleTest::typedWordPos(const char* word, int nth)
{
  for(Element* s : scribbleArea->currPage->children()) {
    if(s->isTextWord() && static_cast<SvgText*>(s->node)->text() == word && nth-- == 0)
      return s->bbox().center();
  }
  SCRIBBLE_LOG("ScribbleTest: typed word %s not found", word);
  return Point(0, 0);
}

// with SCRIBBLE_TEST_PNG set, save the screen as <outPath>/<name>.png
void ScribbleTest::snap(const char* name)
{
  if(!getenv("SCRIBBLE_TEST_PNG"))
    return;
  screenPaint->beginFrame();
  scribbleArea->doPaintEvent(screenPaint);
  screenPaint->endFrame();
  auto enc = screenImg->encodePNG();
  std::ofstream strm((outPath + "/" + name + ".png").c_str(), std::ios::binary);
  strm.write((char*)enc.data(), enc.size());
}

// keyboard input, as the text bar of the main window gets it
void ScribbleTest::typeText(const char* s)
{
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_TEXTINPUT;
  strncpy(event.text.text, s, sizeof(event.text.text) - 1);
  ScribbleApp::gui->sdlEvent(&event);
}

void ScribbleTest::typeKey(int key, int mod)
{
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_KEYDOWN;
  event.key.state = SDL_PRESSED;
  event.key.keysym.sym = key;
  event.key.keysym.mod = mod;
  ScribbleApp::gui->sdlEvent(&event);
  event.type = SDL_KEYUP;
  event.key.state = SDL_RELEASED;
  ScribbleApp::gui->sdlEvent(&event);
}

// report a failed check of a typed text test
void ScribbleTest::expect(bool ok, const char* what)
{
  if(!ok)
    SCRIBBLE_LOG("ScribbleTest: FAILED: %s; text '%s', cursor %d, layout error %g\n", what,
        scribbleArea->textCurrent().c_str(), scribbleArea->textCursor(), scribbleArea->textLayoutError());
}

// a session was started, and reading the page for it moved nothing
void ScribbleTest::expectOpen(const char* what)
{
  expect(scribbleArea->textActive() && scribbleArea->textLayoutError() < 0.5, what);
}

// placing the caret there and ending the session without typing changes nothing in the document
void ScribbleTest::expectUntouched(Point pos, const char* what)
{
  auto dirty = [this](){
    int n = scribbleDoc->document->dirtyCount;
    for(Page* p : scribbleDoc->document->pages)
      n += p->dirtyCount;
    return n;
  };
  int before = dirty();
  tap(pos);
  expectOpen(what);
  scribbleArea->textEnd();
  expect(dirty() == before && !scribbleArea->textActive(), what);
}

// type at the caret, without the text bar
void ScribbleTest::insertText(const char* s)
{
  std::string text = scribbleArea->textCurrent();
  int cursor = scribbleArea->textCursor();
  size_t pos = 0;
  for(int n = 0; pos < text.size(); ++pos) {
    if((text[pos] & 0xC0) != 0x80 && n++ == cursor) break;
  }
  int nchars = 0;
  for(const char* c = s; *c; ++c)
    if((*c & 0xC0) != 0x80) ++nchars;
  text.insert(pos, s);
  scribbleArea->textUpdate(text.c_str(), cursor + nchars);
}

// backspace at the caret, without the text bar
void ScribbleTest::backspace(int n)
{
  for(; n > 0; --n) {
    std::string text = scribbleArea->textCurrent();
    int cursor = scribbleArea->textCursor();
    if(cursor <= 0) {
      scribbleArea->textEdgeMove(-1, true);
      continue;
    }
    size_t end = 0;
    for(int k = 0; end < text.size(); ++end) {
      if((text[end] & 0xC0) != 0x80 && k++ == cursor) break;
    }
    size_t start = end - 1;
    while(start > 0 && (text[start] & 0xC0) == 0x80) --start;
    text.erase(start, end - start);
    scribbleArea->textUpdate(text.c_str(), cursor - 1);
  }
}

// text of the session with each run of spaces as one space
std::string ScribbleTest::flowText()
{
  std::string s = scribbleArea->textCurrent(), res;
  for(char c : s) {
    if(c != ' ' || res.empty() || res.back() != ' ')
      res.push_back(c);
  }
  return res;
}

// place the caret before (or after) the nth handwritten word of the session
void ScribbleTest::caretAtInk(int nth, bool after)
{
  std::string s = scribbleArea->textCurrent();
  size_t pos = 0;
  for(int n = 0; n <= nth && pos != std::string::npos; ++n)
    pos = s.find(ScribbleArea::TEXT_INK_MARK, n > 0 ? pos + 1 : 0);
  int cursor = 0;
  for(size_t ii = 0; ii < pos && ii < s.size(); ++ii)
    if((s[ii] & 0xC0) != 0x80) ++cursor;
  scribbleArea->textUpdate(s.c_str(), cursor + (after ? 1 : 0));
}

int ScribbleTest::countStrokes()
{
  int n = 0;
  for(Element* s : scribbleArea->currPage->children())
    if(s->isPathElement()) ++n;
  return n;
}

// typed text in a document saved by this version: the text of test 17, edited with the keyboard
void ScribbleTest::test18()
{
  scribbleArea->gotoPos(0, Point(0,0));
  scribbleMode->setMode(MODE_TEXT);
  // caret after the last word of the text
  Point pos = typedWordPos("page");
  tap(pos + Point(30, 0));
  expectOpen("test 18: open saved text");
  std::string text = scribbleArea->textInitial();
  expect(StringRef(text).endsWith("at the right edge of the page") && scribbleArea->textInitialCursor() == int(text.size()),
      "test 18: text read, caret at its end");
  typeText(" as");
  typeText(" before");
  typeKey(SDLK_BACKSPACE);
  typeKey(SDLK_LEFT);
  typeText("X");
  snap("test18_a_keys");
  // Enter: the rest of the text goes to a new line, in the same text
  typeKey(SDLK_HOME);
  for(int ii = 0; ii < 16; ++ii)
    typeKey(SDLK_RIGHT);
  typeKey(SDLK_RETURN);
  typeText("And ");
  expect(scribbleArea->textCurrent().find("\nAnd ") != std::string::npos, "test 18: Enter makes a new line in the text");
  snap("test18_b_enter");
  // Up: the caret goes to the line above
  typeKey(SDLK_UP);
  typeText("up");
  expect(scribbleArea->textCurrent().find("up") < scribbleArea->textCurrent().find("\nAnd "), "test 18: Up moves the caret a line up");
  // Escape ends typing
  typeKey(SDLK_ESCAPE);
  expect(!scribbleArea->textActive(), "test 18: Escape ends the session");
  snap("test18_c_done");
  // a word typed two lines below is a text of its own; Backspace at its start removes the empty line
  //  between, which connects the two, and once more joins the lines with a space
  Point last = typedWordPos("befoXr");
  tap(Point(last.x, last.y + 80));
  typeText("tail");
  expect(scribbleArea->textCurrent() == "tail", "test 18: a text of its own two lines below");
  typeKey(SDLK_HOME);
  typeKey(SDLK_BACKSPACE);
  expect(StringRef(scribbleArea->textCurrent()).endsWith("befoXr\ntail"), "test 18: Backspace removes the empty line above");
  typeKey(SDLK_BACKSPACE);
  expect(StringRef(scribbleArea->textCurrent()).endsWith("befoXr tail"), "test 18: Backspace joins two lines with a space");
  typeKey(SDLK_ESCAPE);
  expectUntouched(typedWordPos("tail"), "test 18: open and close");
  snap("test18_d_joined");
}

// typed text added to a document of a previous version: the output of test 7 (handwriting only)
void ScribbleTest::test19()
{
  scribbleArea->gotoPos(0, Point(0,0));
  scribbleMode->setMode(MODE_TEXT);
  // placing the caret in old handwriting moves nothing
  expectUntouched(Point(300, 220), "test 19: open and close old handwriting");
  expectUntouched(Point(130, 180), "test 19: open and close old handwriting (2)");
  tap(Point(130, 380));
  typeText("Typed below old handwriting,");
  typeKey(SDLK_RETURN);
  typeText("on the next line too.");
  typeKey(SDLK_ESCAPE);
  // and in the middle of it
  tap(Point(300, 220));
  typeText("typed between old strokes");
  snap("test19_a_typing");
  scribbleMode->setMode(MODE_STROKE);
  s1(300, 240);
  snap("test19_b_done");
}

// typed words stay on the ruled lines, wrap at the right edge, and push and are pushed like handwriting
void ScribbleTest::test17()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  // two lines of "handwriting", of 3 words with 4 strokes each
  for(int offset = 15; offset < 420; offset += 139) {
    for(int ii = 0; ii < 4; ++ii)
      s1(offset + 30*ii, 0);
  }
  for(int offset = 5; offset < 420; offset += 141) {
    for(int ii = 0; ii < 4; ++ii)
      s1(offset + 30*ii, 40);
  }
  snap("test17_a_ink");

  // type on an empty line
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 300));
  scribbleArea->textUpdate("Typed words sit on the ruled lines", 34);
  snap("test17_b_typing");
  scribbleArea->textEnd();

  // edit that text: tap a word; the longer text wraps
  tap(typedWordPos("sit"));
  expectOpen("test 17: open a typed line");
  expect(scribbleArea->textInitial() == "Typed words sit on the ruled lines", "test 17: text of a typed line");
  scribbleArea->textUpdate("Typed words now sit on the ruled lines, and wrap at the right edge of the page", 15);
  snap("test17_c_editing");
  scribbleArea->textEnd();

  // the wrapped lines are read as one paragraph; Enter at its end starts a new line in the same text
  Point lastword = typedWordPos("page");
  tap(lastword + Point(30, 0));
  expectOpen("test 17: open a wrapped paragraph");
  expect(scribbleArea->textInitial() == "Typed words now sit on the ruled lines, and wrap at the right edge of the page",
      "test 17: a wrap is read as a space");
  insertText("\nA new line.");
  scribbleArea->textEnd();
  snap("test17_d_newline");
  tap(typedWordPos("new"));
  expectOpen("test 17: open two paragraphs");
  expect(StringRef(scribbleArea->textInitial()).endsWith("of the page\nA new line."), "test 17: a paragraph end is read as a new line");
  scribbleArea->textEnd();

  // type between two handwritten words: the handwriting is pushed along, and wraps
  tap(Point(228, 180));
  expectOpen("test 17: open handwriting");
  insertText("typing between handwritten words pushes them");
  snap("test17_e_insert");
  scribbleArea->textEnd();
  undo();
  snap("test17_f_undo");
  redo();

  // ruled insert space before a typed word: typed words reflow like handwritten ones
  scribbleMode->setMode(MODE_INSSPACERULED);
  Point p = toScreen(typedWordPos("words") - Point(35, 0));  // in the space before the word
  ie(p.x, p.y, 0, pen, press);
  ie(p.x + 100, p.y, 0, pen);
  ie(p.x + 200, p.y, 0, pen);
  ie(0, 0, 0, pen, release);
  snap("test17_g_reflow");

  // delete the last paragraph
  scribbleMode->setMode(MODE_TEXT);
  tap(typedWordPos("new"));
  expectOpen("test 17: open reflowed text");
  // (the reflow of the insert space tool has joined it to the line before)
  std::string text = scribbleArea->textInitial();
  expect(text.rfind(" A new line.") != std::string::npos, "test 17: the last sentence after the reflow");
  text.erase(std::min(text.size(), text.rfind(" A new line.")));
  scribbleArea->textUpdate(text.c_str(), 0);
  scribbleArea->textEnd();
  snap("test17_h_deleted");
}

// typed and handwritten words in one flow
void ScribbleTest::test20()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  // two short lines of "handwriting", each of 2 words with 4 strokes
  for(int line = 0; line < 2; ++line) {
    for(int offset = 15; offset < 280; offset += 139) {
      for(int ii = 0; ii < 4; ++ii)
        s1(offset + 30*ii, 40*line);
    }
  }
  const int nstrokes = countStrokes();
  const std::string mark = ScribbleArea::TEXT_INK_MARK;
  const std::string twolines = mark + " " + mark + "\n" + mark + " " + mark;
  scribbleMode->setMode(MODE_TEXT);

  // the two lines are two paragraphs of handwritten words; typing before them pushes them to the next lines
  tap(Point(90, 180));
  expectOpen("test 20: open handwriting");
  expect(flowText() == twolines, "test 20: handwriting read as words");
  expect(scribbleArea->textInitialCursor() == 0, "test 20: caret before the first word");
  insertText("Typing here pushes the handwriting ");
  snap("test20_a_push");
  scribbleArea->textEnd();
  expectUntouched(typedWordPos("pushes"), "test 20: open and close typed and handwritten words");
  // deleting it pulls them back
  tap(typedWordPos("Typing") - Point(40, 0));
  expectOpen("test 20: open pushed handwriting");
  std::string text = scribbleArea->textInitial();
  text.erase(0, text.find(mark));
  scribbleArea->textUpdate(text.c_str(), 0);
  snap("test20_b_pull");
  scribbleArea->textEnd();
  tap(Point(90, 180));
  expectOpen("test 20: open pulled back handwriting");
  expect(flowText() == twolines, "test 20: handwriting back on two lines");

  // backspace after a handwritten word deletes it; undo brings it back
  caretAtInk(1, true);
  backspace(1);
  scribbleArea->textEnd();
  expect(countStrokes() == nstrokes - 4, "test 20: backspace deletes a handwritten word");
  snap("test20_c_deleted");
  undo();
  expect(countStrokes() == nstrokes, "test 20: undo restores the handwritten word");

  // Enter between two handwritten words, then backspace: split and joined again
  tap(Point(90, 180));
  caretAtInk(1, false);
  insertText("\n");
  expect(flowText() == mark + " \n" + mark + "\n" + mark + " " + mark, "test 20: split");
  snap("test20_d_split");
  backspace(1);
  expect(flowText() == twolines, "test 20: split and joined");
  scribbleArea->textEnd();

  // two typed lines moved apart with the insert space tool are two texts
  tap(Point(130, 420));
  insertText("first line\nsecond line");
  scribbleArea->textEnd();
  scribbleMode->setMode(MODE_INSSPACERULED);
  Point p = toScreen(typedWordPos("second") - Point(40, 0));
  ie(p.x, p.y, 0, pen, press);
  ie(p.x, p.y + 40, 0, pen);
  ie(p.x, p.y + 80, 0, pen);
  ie(0, 0, 0, pen, release);
  scribbleMode->setMode(MODE_TEXT);
  tap(typedWordPos("first"));
  expectOpen("test 20: open the first of two lines moved apart");
  expect(scribbleArea->textInitial() == "first line", "test 20: lines moved apart are not connected");
  tap(typedWordPos("second") - Point(40, 0));
  expectOpen("test 20: open the second of two lines moved apart");
  expect(scribbleArea->textInitial() == "second line", "test 20: lines moved apart are not connected (2)");
  // and connected again when the empty lines between them are removed
  backspace(1);
  backspace(1);
  expect(scribbleArea->textActive() && scribbleArea->textCurrent() == "first line\nsecond line", "test 20: lines pulled back together");
  scribbleArea->textEnd();
  snap("test20_e_done");
}

// the text tool with a finger and with the mouse
void ScribbleTest::test21()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  ScribbleInput* input = scribbleArea->scribbleInput.get();
  const inputmode_t touchmode = input->singleTouchMode, mousemode = input->mouseMode;
  input->singleTouchMode = INPUTMODE_PAN;
  input->mouseMode = INPUTMODE_PAN;
  scribbleMode->setMode(MODE_TEXT);

  // a finger tap places the caret
  Point p = toScreen(Point(130, 220));
  ie(p.x, p.y, 1, INPUTSOURCE_TOUCH, press);
  ie(p.x, p.y, 1, INPUTSOURCE_TOUCH, release);
  expect(scribbleArea->textActive(), "test 21: finger tap starts typing");
  insertText("typed after a finger tap");
  scribbleArea->textEnd();
  // a finger drag pans
  Point corner = scribbleArea->screenToDim(Point(0, 0));
  ie(p.x, p.y + 100, 1, INPUTSOURCE_TOUCH, press);
  ie(p.x, p.y + 60, 1, INPUTSOURCE_TOUCH);
  ie(p.x, p.y + 20, 1, INPUTSOURCE_TOUCH);
  ie(p.x, p.y + 20, 1, INPUTSOURCE_TOUCH, release);
  expect(!scribbleArea->textActive(), "test 21: finger drag does not start typing");
  expect(scribbleArea->screenToDim(Point(0, 0)).y > corner.y + 20, "test 21: finger drag pans");
  scribbleArea->gotoPos(0, Point(0,0));
  // a mouse click places the caret, here in the text typed before
  p = toScreen(typedWordPos("finger"));
  ie(p.x, p.y, 1, INPUTSOURCE_MOUSE, press);
  ie(p.x, p.y, 1, INPUTSOURCE_MOUSE, release);
  expectOpen("test 21: mouse click starts typing");
  expect(scribbleArea->textInitial() == "typed after a finger tap", "test 21: mouse click opens the text there");
  scribbleArea->textUpdate("typed after a finger tap and a mouse click", 42);
  scribbleArea->textEnd();
  input->singleTouchMode = touchmode;
  input->mouseMode = mousemode;
  scribbleMode->setMode(MODE_STROKE);
  snap("test21_done");
}

// joining lines, and drawings
void ScribbleTest::test22()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  scribbleMode->setMode(MODE_TEXT);

  // backspace at the start of a line joins it to the one above with a space
  tap(Point(130, 100));
  insertText("alpha beta\ngamma delta");
  scribbleArea->textUpdate(scribbleArea->textCurrent().c_str(), 11);  // before gamma
  backspace(1);
  expect(scribbleArea->textCurrent() == "alpha beta gamma delta" && scribbleArea->textCursor() == 10, "test 22: joined lines keep a space");
  scribbleArea->textEnd();

  // at the start of a wrapped line, backspace only moves the caret to the end of the line above
  tap(Point(130, 180));
  insertText("a line of typed words long enough to wrap around to the next line of the page");
  scribbleArea->textEnd();
  Point second = typedWordPos("next");
  for(Element* s : scribbleArea->currPage->children()) {
    // first word of the second line
    if(s->isTextWord() && std::abs(s->bbox().center().y - second.y) < 10 && s->bbox().center().x < second.x)
      second = s->bbox().center();
  }
  tap(Point(second.x - 400, second.y));
  expectOpen("test 22: open a wrapped paragraph");
  std::string text = scribbleArea->textCurrent();
  int cursor = scribbleArea->textCursor();
  backspace(1);
  expect(scribbleArea->textCurrent() == text && scribbleArea->textCursor() == cursor - 1, "test 22: backspace at a wrap moves the caret only");
  scribbleArea->textEnd();
  snap("test22_a_joins");

  // a drawing: a stroke three lines tall
  scribbleMode->setMode(MODE_STROKE);
  Point d = toScreen(Point(200, 410));
  ie(d.x, d.y, 0, pen, press);
  ie(d.x + 150, d.y + 60, 0, pen);
  ie(d.x, d.y + 120, 0, pen);
  ie(d.x + 150, d.y + 120, 0, pen);
  ie(0, 0, 0, pen, release);
  Element* drawing = NULL;
  for(Element* s : scribbleArea->currPage->children())
    if(s->isPathElement()) drawing = s;
  Rect drawn = drawing ? drawing->bbox() : Rect();
  scribbleMode->setMode(MODE_TEXT);
  // text typed on the line above it does not flow into it: it moves down, whole
  tap(Point(130, 380));
  insertText("text above a drawing that is long enough to need a second line for its last words");
  scribbleArea->textEnd();
  Rect moved = drawing ? drawing->bbox() : Rect();
  Dim dy = moved.top - drawn.top;
  expect(drawing && std::abs(moved.left - drawn.left) < 0.5 && dy > 39 && std::abs(dy - 40*std::round(dy/40)) < 0.5
      && std::abs(moved.width() - drawn.width()) < 0.5, "test 22: a drawing moves down whole");
  // text typed on a line of the drawing is a label: one line, and nothing else moves
  tap(Point(380, moved.center().y));
  expect(scribbleArea->textActive() && scribbleArea->textInitial().empty(), "test 22: a label starts empty");
  expect(scribbleArea->textUpdate("label\n", 6) && scribbleArea->textCurrent() == "label", "test 22: a label has one line");
  insertText(" of the drawing, as long as needed");
  scribbleArea->textEnd();
  expect(drawing && drawing->bbox() == moved, "test 22: a label moves nothing");
  tap(typedWordPos("label"));
  expectOpen("test 22: open a label");
  expect(scribbleArea->textInitial() == "label of the drawing, as long as needed", "test 22: a label is read alone");
  scribbleArea->textEnd();
  expectUntouched(typedWordPos("drawing"), "test 22: open and close the text above a drawing");
  expectUntouched(typedWordPos("wrap"), "test 22: open and close a wrapped paragraph");
  scribbleMode->setMode(MODE_STROKE);
  snap("test22_b_drawing");
}

int ScribbleTest::dirtyCount()
{
  int n = scribbleDoc->document->dirtyCount;
  for(Page* p : scribbleDoc->document->pages)
    n += p->dirtyCount;
  return n;
}

// pasting text, and the selection of the typing bar
void ScribbleTest::test23()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  ScribbleApp* app = scribbleDoc->app;
  MainWindow* win = ScribbleApp::win;
  scribbleMode->setMode(MODE_TEXT);
  // the mode of the main window is not the one of the test
  const int appmode = app->scribbleMode->getMode();
  app->newClipboard = false;

  // Ctrl+V in the typing bar keeps the line breaks of the clipboard
  SDL_SetClipboardText("one\ntwo\r\nthree\tfour");
  tap(Point(130, 100));
  typeKey(SDLK_v, KMOD_CTRL);
  expect(scribbleArea->textCurrent() == "one\ntwo\nthree four", "test 23: Ctrl+V keeps line breaks");
  // the Paste command of the toolbar: the same, at the caret
  typeKey(SDLK_RETURN);
  app->pasteClipboard();
  expect(scribbleArea->textCurrent() == "one\ntwo\nthree four\none\ntwo\nthree four", "test 23: toolbar Paste at the caret");
  typeKey(SDLK_ESCAPE);
  snap("test23_a_pasted");
  // with no caret nothing is pasted; from another tool, the text tool is chosen
  int before = dirtyCount();
  app->setMode(MODE_STROKE);
  app->pasteClipboard();
  expect(!scribbleArea->textActive() && app->scribbleMode->getMode() == MODE_TEXT && dirtyCount() == before,
      "test 23: Paste of text without a caret selects the text tool only");

  // a long press on the page places the caret and offers to paste
  SDL_SetClipboardText("pasted\nby long press");
  Point lp = toScreen(Point(130, 420));
  scribbleArea->doLongPressAction(scribbleArea->screenToGlobal(lp));
  expect(scribbleArea->textActive() && win->textPopup->isVisible(), "test 23: long press places the caret and shows the popup");
  scribbleArea->doClickAction(lp);  // the tap that ends the long press
  expect(scribbleArea->textActive() && win->textPopup->isVisible(), "test 23: the end of a long press changes nothing");
  win->textPopupPaste->onClicked();
  expect(scribbleArea->textCurrent() == "pasted\nby long press" && !win->textPopup->isVisible(), "test 23: Paste of the popup");

  // Paste of the menu of the typing bar, and text with a line break from the keyboard
  expect(win->textBarMenuPaste != NULL, "test 23: Paste button of the typing bar found");
  typeKey(SDLK_RETURN);
  SDL_SetClipboardText("menu");
  if(win->textBarMenuPaste)
    win->textBarMenuPaste->onClicked();
  typeText("a\nb");
  expect(scribbleArea->textCurrent() == "pasted\nby long press\nmenua\nb", "test 23: menu Paste, and text input with a line break");

  // the selection of the typing bar is shown on the page: here over a line end
  for(int ii = 0; ii < 3; ++ii)
    typeKey(SDLK_LEFT, KMOD_SHIFT);
  int sel0 = 0, sel1 = 0;
  expect(scribbleArea->textSelection(&sel0, &sel1) && sel0 == 25 && sel1 == 28, "test 23: selection of the typing bar");
  snap("test23_b_selection");
  typeText("X");
  expect(scribbleArea->textCurrent() == "pasted\nby long press\nmenuX" && !scribbleArea->textSelection(&sel0, &sel1),
      "test 23: typing replaces the selection");
  // copied text has line breaks
  typeKey(SDLK_RETURN);
  typeText("end");
  for(int ii = 0; ii < 5; ++ii)
    typeKey(SDLK_LEFT, KMOD_SHIFT);
  typeKey(SDLK_c, KMOD_CTRL);
  char* clip = SDL_GetClipboardText();
  expect(clip && std::string(clip) == "X\nend", "test 23: copied text has line breaks");
  SDL_free(clip);
  // Return replaces a selection
  typeKey(SDLK_RETURN);
  expect(scribbleArea->textCurrent() == "pasted\nby long press\nmenu\n", "test 23: Return replaces the selection");
  typeKey(SDLK_BACKSPACE);
  typeKey(SDLK_ESCAPE);

  // the saved toolbar layout of before the save button is replaced
  ScribbleConfig oldcfg;
  oldcfg.loadConfigString("<map><string name=\"toolBars2\" value=\"docTitle,stretch,tools,separator,undoRedoBtn,"
      "separator,seltools,separator,actionShow_Bookmarks,actionShow_Clippings,actionSplitView,separator,"
      "actionOverflow_Menu\"/></map>");
  expect(strstr(oldcfg.String("toolBars2"), "actionSave") != NULL, "test 23: old toolbar layout gets the save button");

  // what Write copies is markup, which is still pasted as a drawing
  expect(ScribbleApp::isPlainText(" one\ntwo") && !ScribbleApp::isPlainText(" <svg></svg>")
      && !ScribbleApp::isPlainText(" \n") && !ScribbleApp::isPlainText(NULL), "test 23: what is plain text");
  app->setMode(appmode);
  scribbleMode->setMode(MODE_STROKE);
  snap("test23_c_done");
}

// blank lines: the caret crosses them, Backspace and Delete remove them
void ScribbleTest::test24()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  scribbleMode->setMode(MODE_TEXT);
  const std::string first = "first paragraph", second = "second paragraph";
  auto at = [this](const std::string& s, int cursor){
    return scribbleArea->textActive() && scribbleArea->textCurrent() == s && scribbleArea->textCursor() == cursor;
  };
  // two paragraphs with two blank lines between: the text read for editing ends at the second blank
  //  line, so the keys below act at the ends of that text
  tap(Point(130, 100));
  insertText(first.c_str());
  scribbleArea->textEnd();
  tap(Point(130, 220));
  insertText(second.c_str());
  scribbleArea->textEnd();

  // arrows
  int before = dirtyCount();
  tap(Point(130, 180));
  expect(at("\n" + second, 0), "test 24: caret on the second blank line");
  typeKey(SDLK_LEFT);
  expect(at(first + "\n", 16), "test 24: Left to the blank line above");
  typeKey(SDLK_LEFT);
  expect(at(first + "\n", 15), "test 24: Left to the end of the paragraph above");
  typeKey(SDLK_RIGHT);
  typeKey(SDLK_RIGHT);
  expect(at("\n" + second, 0), "test 24: Right to the blank line below");
  typeKey(SDLK_RIGHT);
  expect(at("\n" + second, 1), "test 24: Right to the start of the paragraph below");
  typeKey(SDLK_LEFT);
  typeKey(SDLK_UP);
  expect(at(first + "\n", 16), "test 24: Up to the blank line above");
  typeKey(SDLK_UP);
  expect(at(first + "\n", 0), "test 24: Up into the paragraph above");
  typeKey(SDLK_DOWN);
  typeKey(SDLK_DOWN);
  expect(at("\n" + second, 0), "test 24: Down across the blank lines");
  typeKey(SDLK_DOWN);
  expect(at("\n" + second, 1), "test 24: Down into the paragraph below");
  snap("test24_a_arrows");
  typeKey(SDLK_ESCAPE);
  expect(dirtyCount() == before, "test 24: moving the caret changes nothing");

  // Backspace on a blank line removes the blank line above it, then the line itself
  Point secondpos = typedWordPos("second");
  tap(Point(130, 180));
  typeKey(SDLK_BACKSPACE);
  expect(at(first + "\n\n" + second, 16), "test 24: Backspace removes the blank line above");
  typeKey(SDLK_BACKSPACE);
  expect(at(first + "\n" + second, 15), "test 24: Backspace removes the blank line of the caret");
  typeKey(SDLK_ESCAPE);
  expect(std::abs(typedWordPos("second").y - (secondpos.y - 80)) < 0.5, "test 24: the paragraph below moved up two lines");
  undo();
  undo();
  expect(std::abs(typedWordPos("second").y - secondpos.y) < 0.5, "test 24: undo puts the blank lines back");
  // Delete does the same from above
  tap(Point(130, 140));
  expect(at(first + "\n", 16), "test 24: caret on the first blank line");
  typeKey(SDLK_DELETE);
  expect(at(first + "\n\n" + second, 16), "test 24: Delete removes the blank line below");
  typeKey(SDLK_DELETE);
  expect(at(first + "\n" + second, 16), "test 24: Delete removes the blank line of the caret");
  typeKey(SDLK_ESCAPE);
  expect(std::abs(typedWordPos("second").y - (secondpos.y - 80)) < 0.5, "test 24: the paragraph below moved up two lines (2)");

  // a blank line under a drawing: Backspace and Left move the caret, and nothing else
  scribbleMode->setMode(MODE_STROKE);
  Point d = toScreen(Point(200, 250));
  ie(d.x, d.y, 0, pen, press);
  ie(d.x + 150, d.y + 60, 0, pen);
  ie(d.x, d.y + 120, 0, pen);
  ie(0, 0, 0, pen, release);
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 460));
  insertText("below");
  scribbleArea->textEnd();
  Point below = typedWordPos("below");
  before = dirtyCount();
  tap(Point(130, 420));
  typeKey(SDLK_BACKSPACE);
  expect(scribbleArea->textActive() && scribbleArea->textCurrent().empty(), "test 24: Backspace under a drawing moves the caret up");
  typeKey(SDLK_LEFT);
  typeKey(SDLK_DOWN);
  typeKey(SDLK_DOWN);
  typeKey(SDLK_DOWN);
  typeKey(SDLK_ESCAPE);
  expect(dirtyCount() == before && typedWordPos("below") == below, "test 24: nothing moved under the drawing");
  scribbleMode->setMode(MODE_STROKE);
  snap("test24_b_done");
}

// back and forth test for whiteboard

void ScribbleTest::waitForSync()
{
  // wait until all items are sent and echoed back from server, then wait until slave has received all items (same number of byyes)
  // alternative, wait until master and slave stroke counts are equal?
  ScribbleSync* ss = scribbleDoc->scribbleSync;
  while(ss->canSendHist() || ss->rcvdPos != ss->sentPos || ss->bytesRcvd > syncSlave->scribbleDoc->scribbleSync->bytesRcvd)
    ScribbleApp::processEvents();
}

void ScribbleTest::synctest01()
{
  scribbleArea->gotoPos(0, Point(0,0));
  hr(150, 100);
  s2(200, 100);
  f2(250, 100);
  doCommand(ID_SELALL);

  waitForSync();
  syncSlave->synctest01slave1();

  // move the selection
  ie(200, 100, 0, pen, press);
  ie(210, 120, 0, pen);
  ie(220, 160, 0, pen);
  ie(0, 0, 0, pen, release);

  waitForSync();
  syncSlave->synctest01slave2();
}

void ScribbleTest::synctest01slave1()
{
  scribbleArea->gotoPos(0, Point(0,0));
  s2(550, 550);
  // apply free eraser to image
  scribbleMode->setMode(MODE_ERASERULED);
  ie(245, 101, 0, pen, press);
  ie(270, 99, 0, pen);
  ie(300, 100, 0, pen);
  ie(0, 0, 0, pen, release);
}

void ScribbleTest::synctest01slave2()
{
  // restore the deleted stroke
  undo();

  // disconnect and reconnect to whiteboard
  startSyncTest(16);
  // wait for connection
  while(!scribbleDoc->scribbleSync->isSyncActive())
    ScribbleApp::processEvents();
}
