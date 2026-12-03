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
    &ScribbleTest::test24,
    &ScribbleTest::test25,
    &ScribbleTest::test26,
    &ScribbleTest::test27,
    &ScribbleTest::test28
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
  typeKey(SDLK_HOME, KMOD_CTRL);  // the start of the text; without Ctrl, of the line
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

// text typed one character at a time, as from a keyboard
void ScribbleTest::typeChars(const char* s)
{
  for(const char* c = s; *c; ++c) {
    char one[2] = {*c, 0};
    typeText(one);
  }
}

// a key given to the typing bar alone: is it handled there?
bool ScribbleTest::barKey(int key, int mod)
{
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_KEYDOWN;
  event.key.state = SDL_PRESSED;
  event.key.keysym.sym = key;
  event.key.keysym.mod = mod;
  return ScribbleApp::win->textBarEdit->sdlEvent(ScribbleApp::gui, &event);
}

int ScribbleTest::countTyped(const char* word)
{
  int n = 0;
  for(Element* s : scribbleArea->currPage->children())
    if(s->isTextWord() && static_cast<SvgText*>(s->node)->text() == word) ++n;
  return n;
}

// boxes: made and resized with the box tool; typed text wraps in them, on the ruled lines of the page; a
//  box grows with its text and pushes what is under it
void ScribbleTest::test25()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  Page* page = scribbleArea->currPage;
  const Dim yr = 40;
  auto drag = [this](Point a, Point b){
    Point p = toScreen(a), q = toScreen(b);
    ie(p.x, p.y, 0, pen, press);
    ie((p.x + q.x)/2, (p.y + q.y)/2, 0, pen);
    ie(q.x, q.y, 0, pen);
    ie(0, 0, 0, pen, release);
  };
  auto ink = [this](Point c){
    scribbleMode->setMode(MODE_STROKE);
    Point p = toScreen(c);
    ie(p.x - 10, p.y + 8, 0, pen, press);
    ie(p.x, p.y - 8, 0, pen);
    ie(p.x + 10, p.y + 6, 0, pen);
    ie(0, 0, 0, pen, release);
    for(Element* s : scribbleArea->currPage->children())
      if(s->isPathElement() && !s->isBox() && s->bbox().contains(c)) return s;
    return (Element*)NULL;
  };
  auto boxRects = [page](){
    std::vector<Rect> res;
    for(Element* s : page->children())
      if(s->isBox()) res.push_back(s->boxRect());
    std::sort(res.begin(), res.end(), [](const Rect& a, const Rect& b){ return a.left < b.left; });
    return res;
  };
  auto same = [](const Rect& a, const Rect& b){
    return std::abs(a.left - b.left) < 0.01 && std::abs(a.top - b.top) < 0.01
        && std::abs(a.right - b.right) < 0.01 && std::abs(a.bottom - b.bottom) < 0.01;
  };
  auto onLines = [yr](const Rect& r){
    return std::abs(r.top/yr - std::round(r.top/yr)) < 1E-6 && std::abs(r.bottom/yr - std::round(r.bottom/yr)) < 1E-6;
  };
  // typed words: where the base line of each is in its ruled line (the same number for all of them, in a
  //  box or not), and whether those with their center in r are inside r from left to right
  auto baseOffsets = [page, yr](Dim* lo, Dim* hi){
    int n = 0;
    *lo = MAX_DIM;
    *hi = -MAX_DIM;
    for(Element* s : page->children()) {
      if(!s->isTextWord()) continue;
      SvgText* t = static_cast<SvgText*>(s->node);
      Dim y = t->getTransform().mult(Point(t->m_x[0], t->m_y[0])).y;
      Dim off = y - page->getYforLine(page->getLine(s));
      *lo = std::min(*lo, off);
      *hi = std::max(*hi, off);
      ++n;
    }
    return n;
  };
  auto wordsIn = [page](const Rect& r, bool* inside){
    int n = 0;
    *inside = true;
    for(Element* s : page->children()) {
      if(!s->isTextWord() || !r.contains(s->com())) continue;
      ++n;
      if(s->bbox().left < r.left || s->bbox().right > r.right) *inside = false;
    }
    return n;
  };
  auto typeAtEnd = [this](const char* text){
    scribbleArea->textUpdate(scribbleArea->textCurrent().c_str(), 100000);
    insertText(text);
  };
  Dim lo = 0, hi = 0;
  bool inside = false;

  // the box tool: a drag makes a box that covers whole lines; a small one makes nothing
  scribbleMode->setMode(MODE_BOX);
  drag(Point(120, 130), Point(330, 230));
  std::vector<Rect> bx = boxRects();
  const Rect boxA = Rect::ltrb(120, 120, 330, 240);
  expect(bx.size() == 1 && same(bx[0], boxA), "test 25: a drag makes a box on the ruled lines");
  scribbleMode->setMode(MODE_STROKE);
  scribbleMode->setMode(MODE_BOX);
  drag(Point(400, 130), Point(430, 135));
  expect(boxRects().size() == 1, "test 25: a small drag makes no box");
  undo();
  expect(boxRects().empty(), "test 25: undo removes the box");
  redo();
  scribbleMode->setMode(MODE_STROKE);
  scribbleMode->setMode(MODE_BOX);
  drag(Point(350, 130), Point(540, 230));
  bx = boxRects();
  const Rect boxB = Rect::ltrb(350, 120, 540, 240);
  expect(bx.size() == 2 && same(bx[0], boxA) && same(bx[1], boxB), "test 25: a second box beside the first");

  // in the page: a word above the boxes, a stroke under each box, a word under the first
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 60));
  insertText("above");
  scribbleArea->textEnd();
  Element* underA = ink(Point(200, 300));
  Element* underB = ink(Point(450, 300));
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 380));
  insertText("under");
  scribbleArea->textEnd();
  expect(underA && underB && countTyped("above") == 1 && countTyped("under") == 1, "test 25: content of the page");
  const Rect underA0 = underA->bbox(), underB0 = underB->bbox();
  const Point under0 = typedWordPos("under"), above0 = typedWordPos("above");

  // text typed in a box wraps at its right edge, on the lines of the page; nothing else moves
  tap(Point(140, 140));
  expect(scribbleArea->textActive() && scribbleArea->textCurrent().empty(), "test 25: a tap in a box starts a text there");
  insertText("one two three four five");
  snap("test25_a_typing");
  scribbleArea->textEnd();
  const Point one = typedWordPos("one"), five = typedWordPos("five");
  expect(wordsIn(boxA, &inside) == 5 && inside && page->getLine(one.y) == 3 && page->getLine(five.y) == 4
      && one.x < 200, "test 25: text wraps in the box");
  expect(baseOffsets(&lo, &hi) == 7 && hi - lo < 1E-6 && std::abs(lo - 0.8*yr) < 1E-6,
      "test 25: words in a box are on the ruled lines, as those of the page");
  bx = boxRects();
  expect(bx.size() == 2 && same(bx[0], boxA) && same(bx[1], boxB) && same(underA->bbox(), underA0)
      && same(underB->bbox(), underB0) && typedWordPos("under") == under0 && typedWordPos("above") == above0,
      "test 25: text that fits in a box moves nothing else");
  expectUntouched(Point(250, 180), "test 25: a tap on the text of a box changes nothing");

  // more text than the box holds: it grows by whole lines and pushes what is under it, not what is beside
  tap(Point(140, 140));
  expect(flowText() == "one two three four five", "test 25: the text of the box is read again");
  typeAtEnd(" six seven eight nine ten eleven twelve");
  snap("test25_b_growing");
  scribbleArea->textEnd();
  bx = boxRects();
  const int grown = bx.size() == 2 ? int(std::round((bx[0].bottom - boxA.bottom)/yr)) : 0;
  Rect boxA1 = boxA;
  boxA1.bottom += grown*yr;
  expect(bx.size() == 2 && grown >= 1 && same(bx[0], boxA1) && onLines(bx[0]), "test 25: a full box grows by whole lines");
  expect(wordsIn(boxA1, &inside) == 12 && inside && baseOffsets(&lo, &hi) == 14 && hi - lo < 1E-6
      && std::abs(lo - 0.8*yr) < 1E-6, "test 25: the words of a grown box are in it and on the ruled lines");
  expect(same(underA->bbox(), Rect(underA0).translate(0, grown*yr))
      && approxEq(typedWordPos("under"), under0 + Point(0, grown*yr), 0.01),
      "test 25: what is under a box that grows moves down with it");
  expect(same(bx[1], boxB) && same(underB->bbox(), underB0) && typedWordPos("above") == above0,
      "test 25: what is beside or above a box that grows stays");
  snap("test25_c_grown");
  undo();
  bx = boxRects();
  expect(bx.size() == 2 && same(bx[0], boxA) && same(underA->bbox(), underA0) && typedWordPos("under") == under0
      && wordsIn(boxA, &inside) == 5 && countTyped("twelve") == 0, "test 25: one undo takes back the text and the growth");
  redo();
  bx = boxRects();
  expect(bx.size() == 2 && same(bx[0], boxA1) && countTyped("twelve") == 1
      && same(underA->bbox(), Rect(underA0).translate(0, grown*yr)), "test 25: redo of the growth");

  // a handwritten word in a box is a word of its text: it is pushed along and wraps in the box
  Element* inkB = ink(Point(380, 140));
  expect(inkB != NULL, "test 25: a stroke in the second box");
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(356, 140));
  expect(scribbleArea->textActive() && scribbleArea->textCurrent() == ScribbleArea::TEXT_INK_MARK
      && scribbleArea->textCursor() == 0, "test 25: the stroke is a word of the text of its box");
  insertText("long words pushing ");
  scribbleArea->textEnd();
  expect(inkB && boxB.contains(inkB->bbox()) && page->getLine(inkB) == 4 && wordsIn(boxB, &inside) == 3 && inside
      && same(boxRects()[1], boxB), "test 25: a handwritten word wraps in its box");
  snap("test25_d_ink");

  // text typed above in the page pushes the boxes and what is in them as one
  const Point six0 = typedWordPos("six"), long0 = typedWordPos("long");
  const Rect inkB0 = inkB->bbox();
  tap(Point(200, 60));
  expect(flowText() == "above", "test 25: the text above the boxes is not joined with theirs");
  typeAtEnd("\n\nmore");
  scribbleArea->textEnd();
  bx = boxRects();
  const Rect boxA2 = Rect(boxA1).translate(0, 2*yr), boxB2 = Rect(boxB).translate(0, 2*yr);
  expect(bx.size() == 2 && same(bx[0], boxA2) && same(bx[1], boxB2)
      && approxEq(typedWordPos("six"), six0 + Point(0, 2*yr), 0.01)
      && approxEq(typedWordPos("long"), long0 + Point(0, 2*yr), 0.01)
      && same(inkB->bbox(), Rect(inkB0).translate(0, 2*yr)), "test 25: text above pushes the boxes with their content");
  expect(baseOffsets(&lo, &hi) == 18 && hi - lo < 1E-6, "test 25: the pushed words are on the ruled lines");
  // beside a box, text of the page is a label: it does not wrap and moves nothing
  const int nbefore = dirtyCount();
  expectUntouched(Point(60, boxA2.top + 20), "test 25: a tap beside a box");

  // outlines not shown: the boxes are there all the same
  Element::SHOW_BOXES = false;
  tap(Point(400, boxB2.top + 100));
  expect(scribbleArea->textActive() && flowText() == std::string("long words pushing ") + ScribbleArea::TEXT_INK_MARK + "\n",
      "test 25: an empty line of a box follows the text above it");
  typeAtEnd("hidden outline wraps too");
  snap("test25_e_hidden");
  scribbleArea->textEnd();
  expect(wordsIn(boxRects()[1], &inside) == 7 && inside && page->getLine(typedWordPos("too").y)
      > page->getLine(typedWordPos("hidden").y), "test 25: text wraps in a box whose outline is not shown");
  Element::SHOW_BOXES = true;
  expect(dirtyCount() > nbefore, "test 25: the page was changed");

  // the box tool on an edge of a box: the edge is dragged, to a ruled line
  Rect boxB3 = boxRects()[1];
  scribbleMode->setMode(MODE_STROKE);
  scribbleMode->setMode(MODE_BOX);
  drag(Point(440, boxB3.bottom - 4), Point(440, boxB3.bottom + 70));
  bx = boxRects();
  boxB3.bottom += 2*yr;
  expect(bx.size() == 2 && same(bx[1], boxB3) && onLines(bx[1]), "test 25: dragging the bottom edge resizes the box");
  scribbleMode->setMode(MODE_STROKE);
  scribbleMode->setMode(MODE_BOX);
  drag(Point(boxB3.right + 3, boxB3.top + 3), Point(boxB3.right - 30, boxB3.top + 3));
  bx = boxRects();
  expect(bx.size() == 2 && std::abs(bx[1].right - (boxB3.right - 30)) < 0.01 && std::abs(bx[1].left - boxB3.left) < 0.01
      && std::abs(bx[1].top - boxB3.top) < 0.01 && bx[1].bottom > boxB3.bottom - 0.01 && onLines(bx[1])
      && wordsIn(bx[1], &inside) == 7 && inside,
      "test 25: dragging a corner sideways moves the right edge only, and the text is laid out again");
  undo();
  expect(same(boxRects()[1], boxB3) && wordsIn(boxB3, &inside) == 7 && inside, "test 25: undo of a resize");
  scribbleMode->setMode(MODE_TEXT);
  // the stroke that was under the box is in it now: on its last line, under the line of the tap
  const Rect underB1 = underB->bbox();
  tap(Point(370, boxB3.bottom - 60));
  expect(flowText() == std::string("long words pushing ") + ScribbleArea::TEXT_INK_MARK
      + " hidden outline wraps too\n\n" + ScribbleArea::TEXT_INK_MARK, "test 25: what a resized box takes in is part of its text");
  insertText("last line");
  scribbleArea->textEnd();
  expect(wordsIn(boxB3, &inside) == 9 && inside && baseOffsets(&lo, &hi) == 24 && hi - lo < 1E-6
      && page->getLine(typedWordPos("last").y) == page->getLine(boxB3.bottom - 60) && same(boxRects()[1], boxB3)
      && same(underB->bbox(), underB1), "test 25: text in the lines added to a box is on the ruled lines");
  snap("test25_f_resized");

  // the stroke eraser: on a word in a box, the word; on the outline, the box alone
  auto erase = [this](Point c){
    scribbleMode->setMode(MODE_ERASESTROKE);
    Point p = toScreen(c);
    ie(p.x - 2, p.y, 0, pen, press);
    ie(p.x, p.y, 0, pen);
    ie(p.x + 2, p.y, 0, pen);
    ie(0, 0, 0, pen, release);
  };
  erase(typedWordPos("seven"));
  expect(boxRects().size() == 2 && countTyped("seven") == 0 && countTyped("six") == 1,
      "test 25: the eraser on a word in a box leaves the box");
  erase(Point(boxA2.left, boxA2.top + 60));
  bx = boxRects();
  expect(bx.size() == 1 && same(bx[0], boxB3) && countTyped("six") == 1 && countTyped("one") == 1,
      "test 25: the eraser on the outline removes the box and not its content");
  scribbleMode->setMode(MODE_STROKE);
  snap("test25_g_erased");
  // the ruled eraser: along the first line of a box and along the line under it, the words and not the
  //  box (its top and bottom edges are on those lines); across its left edge, the box too
  const Rect rb = boxRects()[0];
  const int nstrokes = countStrokes();
  scribbleMode->setMode(MODE_ERASERULED);
  drag(Point(rb.left + 20, rb.top + 20), Point(rb.right - 20, rb.top + 20));
  expect(boxRects().size() == 1 && countTyped("long") == 0 && countTyped("words") == 0 && countTyped("pushing") == 1,
      "test 25: the ruled eraser in the first line of a box leaves the box");
  undo();
  scribbleMode->setMode(MODE_ERASERULED);
  drag(Point(rb.left + 20, rb.bottom + 20), Point(rb.right - 20, rb.bottom + 20));
  expect(boxRects().size() == 1 && countTyped("long") == 1, "test 25: the ruled eraser under a box leaves the box");
  scribbleMode->setMode(MODE_ERASERULED);
  drag(Point(rb.left - 20, rb.top + 60), Point(rb.left + 60, rb.top + 60));
  expect(boxRects().empty() && countTyped("pushing") == 0 && countTyped("long") == 1,
      "test 25: the ruled eraser across the edge of a box removes the box");
  undo();
  expect(boxRects().size() == 1 && same(boxRects()[0], rb) && countTyped("pushing") == 1 && countStrokes() == nstrokes,
      "test 25: undo of the ruled eraser");

  // a page without ruling: the lines of a box start at its top edge, every time
  PageProperties blank(560, 800, 0, 0, 100);
  scribbleDoc->setPageProperties(&blank, false, true, false);
  const Dim byr = page->yruling(true);
  scribbleMode->setMode(MODE_BOX);
  drag(Point(120, 613), Point(330, 613 + 1.8*byr));
  bx = boxRects();
  const Rect free = bx.empty() ? Rect() : bx[0];
  expect(bx.size() == 2 && std::abs(free.top - 613) < 0.01 && std::abs(free.height() - 2*byr) < 0.01,
      "test 25: a box on a page without ruling is a whole number of lines high");
  auto baseOf = [page](const char* word){
    for(Element* s : page->children()) {
      if(!s->isTextWord() || static_cast<SvgText*>(s->node)->text() != word) continue;
      SvgText* t = static_cast<SvgText*>(s->node);
      return t->getTransform().mult(Point(t->m_x[0], t->m_y[0])).y;
    }
    return Dim(0);
  };
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(200, free.top + 0.7*byr));
  insertText("unruled");
  scribbleArea->textEnd();
  tap(Point(200, free.top + 1.3*byr));
  insertText("second");
  scribbleArea->textEnd();
  tap(Point(300, free.top + 0.2*byr));
  typeAtEnd(" and some more words here");
  scribbleArea->textEnd();
  bx = boxRects();
  expect(std::abs(baseOf("unruled") - (free.top + 0.8*byr)) < 0.01 && std::abs(baseOf("second") - (free.top + 1.8*byr)) < 0.01,
      "test 25: the lines of a box on a page without ruling start at its top edge");
  const Dim nl = (baseOf("here") - baseOf("unruled"))/byr, ng = bx.size() == 2 ? (bx[0].height() - free.height())/byr : -1;
  expect(nl >= 1.99 && std::abs(nl - std::round(nl)) < 1E-6 && ng >= 0.99 && std::abs(ng - std::round(ng)) < 1E-6
      && baseOf("here") < bx[0].bottom && baseOf("here") > bx[0].bottom - byr && countTyped("here") == 1,
      "test 25: lines and growth of a box on a page without ruling are whole lines from its top edge");
  snap("test25_h_unruled");
  scribbleMode->setMode(MODE_STROKE);
}

// boxes: the handles, the text laid out again when a box is resized, and a box that gets wider for a word
//  that cannot wrap
void ScribbleTest::test27()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  Page* page = scribbleArea->currPage;
  const Dim yr = 40;
  auto drag = [this](Point a, Point b){
    Point p = toScreen(a), q = toScreen(b);
    ie(p.x, p.y, 0, pen, press);
    ie((p.x + q.x)/2, (p.y + q.y)/2, 0, pen);
    ie(q.x, q.y, 0, pen);
    ie(0, 0, 0, pen, release);
  };
  auto boxDrag = [&](Point a, Point b){
    scribbleMode->setMode(MODE_STROKE);
    scribbleMode->setMode(MODE_BOX);
    drag(a, b);
  };
  auto ink = [this](Point c){
    scribbleMode->setMode(MODE_STROKE);
    Point p = toScreen(c);
    ie(p.x - 10, p.y + 8, 0, pen, press);
    ie(p.x, p.y - 8, 0, pen);
    ie(p.x + 10, p.y + 6, 0, pen);
    ie(0, 0, 0, pen, release);
    for(Element* s : scribbleArea->currPage->children())
      if(s->isPathElement() && !s->isBox() && s->bbox().contains(c)) return s;
    return (Element*)NULL;
  };
  auto boxRects = [page](){
    std::vector<Rect> res;
    for(Element* s : page->children())
      if(s->isBox()) res.push_back(s->boxRect());
    std::sort(res.begin(), res.end(), [](const Rect& a, const Rect& b){ return a.left < b.left; });
    return res;
  };
  auto same = [](const Rect& a, const Rect& b){ return approxEq(a, b, 0.01); };
  auto baseOffsets = [page](Dim* lo, Dim* hi){
    int n = 0;
    *lo = MAX_DIM;
    *hi = -MAX_DIM;
    for(Element* s : page->children()) {
      if(!s->isTextWord()) continue;
      SvgText* t = static_cast<SvgText*>(s->node);
      Dim off = t->getTransform().mult(Point(t->m_x[0], t->m_y[0])).y - page->getYforLine(page->getLine(s));
      *lo = std::min(*lo, off);
      *hi = std::max(*hi, off);
      ++n;
    }
    return n;
  };
  auto wordsIn = [page](const Rect& r, bool* inside){
    int n = 0;
    *inside = true;
    for(Element* s : page->children()) {
      if(!s->isTextWord() || !r.contains(s->com())) continue;
      ++n;
      if(s->bbox().left < r.left || s->bbox().right > r.right) *inside = false;
    }
    return n;
  };
  auto lineOf = [&](const char* word){ return page->getLine(typedWordPos(word).y); };
  auto leftOf = [&](const char* word){
    for(Element* s : page->children())
      if(s->isTextWord() && static_cast<SvgText*>(s->node)->text() == word) return s->bbox().left;
    return Dim(-1);
  };
  auto typeAtEnd = [this](const char* text){
    scribbleArea->textUpdate(scribbleArea->textCurrent().c_str(), 100000);
    insertText(text);
  };
  Dim lo = 0, hi = 0;
  bool inside = false;
  const int L = ScribbleArea::BOX_LEFT, T = ScribbleArea::BOX_TOP, R = ScribbleArea::BOX_RIGHT, B = ScribbleArea::BOX_BOTTOM;

  // two boxes side by side, a text of two paragraphs in the first, a stroke under it
  boxDrag(Point(120, 130), Point(330, 230));
  boxDrag(Point(350, 130), Point(540, 230));
  const Rect boxA = Rect::ltrb(120, 120, 330, 240), boxB = Rect::ltrb(350, 120, 540, 240);
  std::vector<Rect> bx = boxRects();
  expect(bx.size() == 2 && same(bx[0], boxA) && same(bx[1], boxB), "test 27: two boxes");
  Element* under = ink(Point(200, 300));
  const Rect under0 = under ? under->bbox() : Rect();
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(140, 140));
  insertText("one two three four five six\nit");
  // the handles of the box that is typed in
  expect(same(scribbleArea->textBoxRect(), boxA), "test 27: the box of the session");
  expect(scribbleArea->boxHandleHit(boxA, Point(120, 120), false) == (L | T)
      && scribbleArea->boxHandleHit(boxA, Point(333, 243), false) == (R | B)
      && scribbleArea->boxHandleHit(boxA, Point(118, 236), false) == (L | B)
      && scribbleArea->boxHandleHit(boxA, Point(225, 122), false) == T
      && scribbleArea->boxHandleHit(boxA, Point(225, 238), false) == B
      && scribbleArea->boxHandleHit(boxA, Point(121, 180), false) == L
      && scribbleArea->boxHandleHit(boxA, Point(330, 184), false) == R
      && scribbleArea->boxHandleHit(boxA, Point(225, 180), false) == 0
      && scribbleArea->boxHandleHit(boxA, Point(170, 120), false) == 0
      && scribbleArea->boxHandleHit(boxA, Point(330, 150), false) == 0, "test 27: corners take two edges, bars one");
  snap("test27_a_handles_typing");
  scribbleArea->textEnd();
  expect(lineOf("one") == 3 && lineOf("four") == 4 && lineOf("it") == 5 && wordsIn(boxA, &inside) == 7 && inside
      && same(boxRects()[0], boxA), "test 27: the text as typed");
  const Dim one0 = leftOf("one");

  // narrower, by the bar of the right side: the text is laid out again, the box grows by whole lines and
  //  pushes what is under it; what is beside it stays
  const int nchanges = dirtyCount();
  boxDrag(Point(330, 180), Point(200, 180));
  bx = boxRects();
  const Rect boxA1 = Rect::ltrb(120, 120, 200, 120 + 7*yr);
  expect(bx.size() == 2 && same(bx[0], boxA1) && same(bx[1], boxB), "test 27: a narrower box grows to hold its text");
  expect(wordsIn(boxA1, &inside) == 7 && inside && lineOf("one") == 3 && lineOf("two") == 4 && lineOf("six") == 8
      && lineOf("it") == 9 && baseOffsets(&lo, &hi) == 7 && hi - lo < 1E-6 && std::abs(lo - 0.8*yr) < 1E-6,
      "test 27: the text of a narrower box is laid out again, on the ruled lines");
  expect(under && same(under->bbox(), Rect(under0).translate(0, 4*yr)), "test 27: a box that grows when resized pushes what is under it");
  snap("test27_b_narrow");
  scribbleMode->setMode(MODE_BOX);
  snap("test27_c_handles_boxtool");
  scribbleMode->setMode(MODE_STROKE);
  undo();
  bx = boxRects();
  expect(bx.size() == 2 && same(bx[0], boxA) && lineOf("four") == 4 && lineOf("it") == 5 && same(under->bbox(), under0)
      && std::abs(leftOf("one") - one0) < 0.01, "test 27: one undo takes back the resize, the text and the push");
  redo();
  expect(same(boxRects()[0], boxA1) && lineOf("it") == 9, "test 27: redo of a resize");

  // wider again: the lines are pulled back, the ends of paragraphs are kept; the box keeps its height
  boxDrag(Point(200, 260), Point(330, 262));
  bx = boxRects();
  const Rect boxA2 = Rect::ltrb(120, 120, 330, 120 + 7*yr);
  expect(same(bx[0], boxA2) && lineOf("three") == 3 && lineOf("four") == 4 && lineOf("six") == 4 && lineOf("it") == 5
      && std::abs(leftOf("it") - one0) < 0.01 && same(under->bbox(), Rect(under0).translate(0, 4*yr)),
      "test 27: a wider box pulls its lines back and keeps its paragraphs");
  // a drag that is cancelled, and a press without a move, change nothing
  const int nbefore = dirtyCount();
  scribbleMode->setMode(MODE_BOX);
  Point p0 = toScreen(Point(330, 260)), p1 = toScreen(Point(220, 260));
  ie(p0.x, p0.y, 0, pen, press);
  ie(p1.x, p1.y, 0, pen);
  expect(scribbleArea->textActive() && std::abs(scribbleArea->textBoxRect().right - 220) < 0.01,
      "test 27: the box follows the drag");
  scribbleArea->scribbleInput->cancelAction();
  expect(!scribbleArea->textActive() && same(boxRects()[0], boxA2) && lineOf("four") == 4 && dirtyCount() == nbefore,
      "test 27: a cancelled resize changes nothing");
  scribbleMode->setMode(MODE_STROKE);
  scribbleMode->setMode(MODE_BOX);
  ie(p0.x, p0.y, 0, pen, press);
  ie(0, 0, 0, pen, release);
  expect(same(boxRects()[0], boxA2) && dirtyCount() == nbefore, "test 27: a press on a handle without a move changes nothing");

  // the left edge: the text moves with it; the top edge, one line down: the text is one line lower
  boxDrag(Point(120, 260), Point(90, 260));
  const Rect boxA3 = Rect::ltrb(90, 120, 330, 120 + 7*yr);
  expect(same(boxRects()[0], boxA3) && std::abs(leftOf("one") - (one0 - 30)) < 0.01 && std::abs(leftOf("it") - (one0 - 30)) < 0.01
      && lineOf("one") == 3 && lineOf("it") == 5, "test 27: the text moves with the left edge");
  boxDrag(Point(210, 120), Point(210, 165));
  const Rect boxA4 = Rect::ltrb(90, 160, 330, 120 + 7*yr);
  expect(same(boxRects()[0], boxA4) && lineOf("one") == 4 && lineOf("four") == 4 && lineOf("five") == 5 && lineOf("it") == 6
      && baseOffsets(&lo, &hi) == 7 && hi - lo < 1E-6, "test 27: the text moves down with the top edge");
  // the bottom edge dragged above the text: the box stays as high as its text
  boxDrag(Point(210, boxA4.bottom), Point(210, 170));
  const Rect boxA5 = Rect::ltrb(90, 160, 330, 160 + 3*yr);
  expect(same(boxRects()[0], boxA5) && lineOf("it") == 6 && wordsIn(boxA5, &inside) == 7 && inside
      && same(under->bbox(), Rect(under0).translate(0, 4*yr)), "test 27: a box is not made lower than its text");

  // a word that is wider than the box: the box gets wider to hold it, and narrower again when it is deleted
  scribbleMode->setMode(MODE_TEXT);
  tap(typedWordPos("it") + Point(12, 0));
  expect(flowText() == "one two three four five six\nit", "test 27: the text of the box");
  typeAtEnd(" extraordinarily-long-unbreakable-word");
  const Rect wide = scribbleArea->textBoxRect();
  expect(wide.right > boxA5.right + yr && wide.right < 560 && std::abs(wide.left - 90) < 0.01, "test 27: a word wider than the box makes it wider");
  snap("test27_d_wider");
  backspace(38);
  expect(same(scribbleArea->textBoxRect(), boxA5), "test 27: the box is as before when the long word is deleted");
  typeAtEnd(" extraordinarily-long-unbreakable-word");
  scribbleArea->textEnd();
  bx = boxRects();
  Rect longword;
  for(Element* s : page->children())
    if(s->isTextWord() && static_cast<SvgText*>(s->node)->text() == "extraordinarily-long-unbreakable-word") longword = s->bbox();
  expect(bx.size() == 2 && same(bx[0], wide) && longword.isValid() && longword.right < wide.right && longword.left > wide.left
      && lineOf("it") + 1 == page->getLine(longword.center().y) && same(bx[1], boxB),
      "test 27: the wider box holds the long word; the box beside it is not moved");
  // made narrower than its longest word, the box stops at the word
  boxDrag(Point(wide.right, wide.center().y), Point(200, wide.center().y));
  bx = boxRects();
  expect(bx[0].right < wide.right + 0.01 && bx[0].right > wide.right - 2 && bx[0].right > longword.right
      && std::abs(bx[0].left - 90) < 0.01 && wordsIn(bx[0], &inside) == 8 && inside,
      "test 27: a box is not made narrower than its longest word");
  undo();
  undo();
  expect(same(boxRects()[0], boxA5) && countTyped("extraordinarily-long-unbreakable-word") == 0, "test 27: undo of the wider box");
  // a word wider than the page: the box stops at the edge of the page
  scribbleMode->setMode(MODE_TEXT);
  tap(typedWordPos("it") + Point(12, 0));
  typeAtEnd(" a-word-that-is-much-wider-than-the-whole-page-and-cannot-wrap-anywhere");
  expect(std::abs(scribbleArea->textBoxRect().right - 560) < 0.01, "test 27: a box does not get wider than the page");
  backspace(71);
  scribbleArea->textEnd();
  expect(same(boxRects()[0], boxA5), "test 27: the box after the long word was deleted");

  // with the text tool: a drag from a handle of the box that is typed in resizes it, and typing goes on
  tap(typedWordPos("five") + Point(30, 0));
  expect(scribbleArea->textActive() && same(scribbleArea->textBoxRect(), boxA5), "test 27: typing in the box");
  scribbleArea->textUpdate(scribbleArea->textCurrent().c_str(), 23);  // after «five»
  insertText("!");
  drag(Point(boxA5.right, boxA5.bottom), Point(boxA5.right - 100, boxA5.bottom + 10));
  bx = boxRects();
  expect(scribbleMode->getMode() == MODE_TEXT && scribbleArea->textActive() && bx.size() == 2
      && std::abs(bx[0].right - (boxA5.right - 100)) < 0.01 && std::abs(bx[0].left - 90) < 0.01,
      "test 27: a handle dragged with the text tool resizes the box, and typing goes on");
  expect(flowText() == "one two three four five! six\nit" && scribbleArea->textCursor() == 24,
      "test 27: the caret is where it was before the resize");
  insertText("?");
  snap("test27_e_resized_typing");
  scribbleArea->textEnd();
  bx = boxRects();
  expect(countTyped("five!?") == 1 && wordsIn(bx[0], &inside) == 7 && inside && baseOffsets(&lo, &hi) == 7 && hi - lo < 1E-6,
      "test 27: typing after a resize");
  // a press on the edge away from the handles places the caret
  const int nboxes = dirtyCount();
  tap(Point(bx[0].left + 40, bx[0].top + 2));
  expect(scribbleArea->textActive() && same(boxRects()[0], bx[0]), "test 27: a tap on the edge away from the handles places the caret");
  scribbleArea->textEnd();
  expect(dirtyCount() == nboxes && dirtyCount() > nchanges, "test 27: that tap changes nothing");

  // a box drawn over text of the page takes the words whose middle is in it, and lays them out for itself:
  //  a word that sticks out goes to the next line, and the box grows for it; the rest of the line stays
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 580));
  insertText("north south east west");
  scribbleArea->textEnd();
  Rect south, east, west;
  for(Element* s : page->children()) {
    if(!s->isTextWord()) continue;
    const std::string word = static_cast<SvgText*>(s->node)->text();
    if(word == "south") south = s->bbox();
    if(word == "east") east = s->bbox();
    if(word == "west") west = s->bbox();
  }
  expect(lineOf("north") == 14 && lineOf("west") == 14, "test 27: a line of text on the page");
  const int ndrawn = dirtyCount();
  boxDrag(Point(110, 565), Point(south.center().x + 4, 595));
  bx = boxRects();
  const Rect boxC = Rect::ltrb(110, 560, south.center().x + 4, 640);
  expect(bx.size() == 3 && same(bx[1], boxC) && lineOf("north") == 14 && lineOf("south") == 15
      && wordsIn(boxC, &inside) == 2 && inside && std::abs(leftOf("south") - leftOf("north")) < 0.01,
      "test 27: a box drawn over text takes its words and lays them out");
  expect(lineOf("east") == 14 && lineOf("west") == 14 && std::abs(leftOf("east") - east.left) < 0.01
      && std::abs(leftOf("west") - west.left) < 0.01, "test 27: the words outside the new box stay");
  snap("test27_f_drawn_over_text");
  undo();
  expect(boxRects().size() == 2 && lineOf("south") == 14 && std::abs(leftOf("south") - south.left) < 0.01 && dirtyCount() == ndrawn,
      "test 27: one undo takes back the box and the layout of its text");
  redo();
  expect(boxRects().size() == 3 && lineOf("south") == 15, "test 27: redo of a box drawn over text");
  scribbleMode->setMode(MODE_STROKE);
  snap("test27_g_done");
}

// handwritten words in a text: undo of one that was deleted, copy, cut and paste with the text they are
//  in, and strokes copied from the page that are pasted while typing
void ScribbleTest::test28()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  Page* page = scribbleArea->currPage;
  ScribbleApp* app = scribbleDoc->app;
  app->newClipboard = false;
  const std::string M = ScribbleArea::TEXT_INK_MARK;
  auto ink = [this](Point c, Dim h){
    scribbleMode->setMode(MODE_STROKE);
    Point p = toScreen(c);
    ie(p.x - 10, p.y + h/2, 0, pen, press);
    ie(p.x, p.y - h/2, 0, pen);
    ie(p.x + 10, p.y + h/2 - 2, 0, pen);
    ie(0, 0, 0, pen, release);
  };
  auto strokes = [page](){
    std::vector<Rect> res;
    for(Element* s : page->children())
      if(s->isPathElement() && !s->isBox()) res.push_back(s->bbox());
    std::sort(res.begin(), res.end(), [](const Rect& a, const Rect& b){ return a.top != b.top ? a.top < b.top : a.left < b.left; });
    return res;
  };
  auto same = [](const Rect& a, const Rect& b){ return approxEq(a, b, 0.02); };
  auto wordBox = [page](const char* word, int nth){
    for(Element* s : page->children())
      if(s->isTextWord() && static_cast<SvgText*>(s->node)->text() == word && nth-- == 0) return s->bbox();
    return Rect();
  };
  auto clipText = [](){
    char* c = SDL_GetClipboardText();
    std::string res(c ? c : "");
    SDL_free(c);
    return res;
  };
  auto select = [this](const Rect& r){
    scribbleMode->setMode(MODE_SELECTRECT);
    Point a = toScreen(Point(r.left - 6, r.top - 6)), b = toScreen(Point(r.right + 6, r.bottom + 6));
    ie(a.x, a.y, 0, pen, press);
    ie((a.x + b.x)/2, (a.y + b.y)/2, 0, pen);
    ie(b.x, b.y, 0, pen);
    ie(0, 0, 0, pen, release);
  };
  auto lineOf = [&](const char* word){ return page->getLine(typedWordPos(word).y); };
  // the caret before or after the nth handwritten word of the text, with the keys
  auto toMark = [&](int nth, bool after){
    const std::string text = scribbleArea->textCurrent();
    size_t pos = 0;
    for(int n = 0; n <= nth && pos != std::string::npos; ++n)
      pos = text.find(M, n > 0 ? pos + 1 : 0);
    int nchars = after ? 1 : 0;
    for(size_t ii = 0; ii < pos && ii < text.size(); ++ii)
      if((text[ii] & 0xC0) != 0x80) ++nchars;
    typeKey(SDLK_HOME, KMOD_CTRL);
    for(int ii = 0; ii < nchars; ++ii)
      typeKey(SDLK_RIGHT);
  };
  auto letters = [&](){
    std::string res = scribbleArea->textCurrent();
    for(size_t pos; (pos = res.find(M)) != std::string::npos;)
      res.erase(pos, M.size());
    return res;
  };

  // a line with a typed word, a handwritten word and a typed word
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 140));
  typeChars("alpha");
  typeKey(SDLK_ESCAPE);
  const Rect alpha = wordBox("alpha", 0);
  ink(Point(alpha.right + 32, 142), 16);
  std::vector<Rect> st = strokes();
  const Rect hand = st.size() == 1 ? st[0] : Rect();
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(hand.right + 14, 140));
  typeChars(" omega");
  expect(flowText() == "alpha " + M + " omega", "test 28: a handwritten word between two typed words");

  // Backspace over the handwritten word, then undo: it is in the text again, where it was
  toMark(0, true);
  typeKey(SDLK_BACKSPACE);
  expect(scribbleArea->textCurrent().find(M) == std::string::npos, "test 28: Backspace takes the handwritten word out");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(flowText() == "alpha " + M + " omega", "test 28: undo puts the handwritten word back");
  typeKey(SDLK_y, KMOD_CTRL);
  expect(scribbleArea->textCurrent().find(M) == std::string::npos, "test 28: redo takes it out again");
  typeKey(SDLK_z, KMOD_CTRL);
  typeKey(SDLK_ESCAPE);
  st = strokes();
  expect(st.size() == 1 && same(st[0], hand) && countTyped("omega") == 1, "test 28: the handwritten word is where it was");
  const int nline = dirtyCount();

  // copy of the line: other apps get the letters, a paste here the handwritten word too
  tap(Point(alpha.center().x, 140));
  typeKey(SDLK_a, KMOD_CTRL);
  typeKey(SDLK_c, KMOD_CTRL);
  expect(clipText() == letters() && clipText().find("omega") != std::string::npos && clipText().find(M) == std::string::npos,
      "test 28: the clipboard holds the typed letters only");
  typeKey(SDLK_END);
  typeKey(SDLK_RETURN);
  typeKey(SDLK_v, KMOD_CTRL);
  expect(flowText() == "alpha " + M + " omega\nalpha " + M + " omega", "test 28: a text is pasted with its handwritten word");
  snap("test28_a_pasted");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(flowText() == "alpha " + M + " omega\n", "test 28: undo takes back the paste");
  typeKey(SDLK_y, KMOD_CTRL);
  expect(flowText() == "alpha " + M + " omega\nalpha " + M + " omega", "test 28: redo pastes the handwritten word again");
  typeKey(SDLK_ESCAPE);
  st = strokes();
  expect(st.size() == 2 && same(st[0], hand) && std::abs(st[1].left - hand.left) < 1 && std::abs(st[1].top - (hand.top + 40)) < 0.02
      && std::abs(st[1].width() - hand.width()) < 0.02 && countTyped("alpha") == 2
      && countTyped("omega") == 2, "test 28: the copy of the handwritten word is in the page, a line lower");
  undo();
  expect(strokes().size() == 1 && countTyped("alpha") == 1 && dirtyCount() == nline, "test 28: one undo takes the pasted line out of the page");
  redo();
  expect(strokes().size() == 2 && countTyped("alpha") == 2, "test 28: redo of the pasted line");

  // cut of the handwritten word alone, pasted at the end of its line: it is moved
  tap(Point(alpha.center().x, 180));
  toMark(1, false);
  typeKey(SDLK_RIGHT, KMOD_SHIFT);
  typeKey(SDLK_x, KMOD_CTRL);
  expect(scribbleArea->textCurrent().find(M) == scribbleArea->textCurrent().rfind(M) && clipText().empty(),
      "test 28: the handwritten word is cut");
  typeKey(SDLK_END);
  typeKey(SDLK_v, KMOD_CTRL);
  expect(StringRef(scribbleArea->textCurrent()).endsWith(("omega" + M).c_str()), "test 28: and pasted at the end of the line");
  typeKey(SDLK_ESCAPE);
  st = strokes();
  const Rect omega2 = wordBox("omega", 1);
  expect(st.size() == 2 && same(st[0], hand) && st[1].left > omega2.right && std::abs(st[1].top - (hand.top + 40)) < 0.02
      && std::abs(st[1].width() - hand.width()) < 0.02, "test 28: the handwritten word is after the last word of its line");
  snap("test28_b_moved");

  // strokes copied with the selection tool and pasted while typing are a word of the text
  ink(Point(420, 500), 20);
  st = strokes();
  const Rect src = st.size() == 3 ? st[2] : Rect();
  select(src);
  doCommand(ID_COPYSEL);
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 260));
  typeChars("see ");
  app->pasteClipboard();
  typeChars(" ok");
  expect(flowText() == "see " + M + " ok", "test 28: strokes pasted while typing are a word of the text");
  typeKey(SDLK_ESCAPE);
  st = strokes();
  const Rect see = wordBox("see", 0), ok = wordBox("ok", 0);
  expect(st.size() == 4 && same(st[3], src) && st[2].left > see.right && st[2].right < ok.left
      && page->getLine(st[2].center().y) == 6 && std::abs(st[2].width() - src.width()) < 0.02
      && std::abs(st[2].height() - src.height()) < 0.02, "test 28: the pasted strokes are between the words, on their line");
  snap("test28_c_strokes");

  // a higher figure gets lines of its own under the paragraph, and what is below moves down
  tap(Point(130, 340));
  typeChars("below");
  typeKey(SDLK_ESCAPE);
  ink(Point(480, 620), 104);
  st = strokes();
  const Rect fig = st.size() == 5 ? st[4] : Rect();
  select(fig);
  doCommand(ID_COPYSEL);
  scribbleMode->setMode(MODE_TEXT);
  tap(Point(130, 300));
  typeChars("fig");
  const int nfig = dirtyCount();
  app->pasteClipboard();
  st = strokes();
  expect(!scribbleArea->textActive() && scribbleArea->hasSelection() && st.size() == 6, "test 28: a high figure ends typing and is pasted, selected");
  Rect pasted;
  for(const Rect& r : st)
    if(std::abs(r.height() - fig.height()) < 0.02 && r.left < 300) pasted = r;
  expect(lineOf("fig") == 7 && lineOf("below") == 11 && pasted.isValid() && page->getLine(pasted.top) == 8
      && page->getLine(pasted.bottom) == 10 && std::abs(pasted.left - wordBox("fig", 0).left) < 2,
      "test 28: the figure has three lines under its paragraph, and the text below moved down");
  snap("test28_d_figure");
  undo();
  undo();
  expect(strokes().size() == 5 && countTyped("fig") == 0 && lineOf("below") == 8 && dirtyCount() <= nfig,
      "test 28: undo takes back the figure and the text");
  scribbleMode->setMode(MODE_STROKE);
  snap("test28_e_done");
}

// keys while typing: undo and redo of what was typed, shortcuts of the application, saving
void ScribbleTest::test26()
{
  scribbleArea->gotoPos(0, Point(0,0));
  PageProperties props(560, 800, 0, 40, 100);
  scribbleDoc->setPageProperties(&props, false, true, false);
  ScribbleApp* app = scribbleDoc->app;
  MainWindow* win = ScribbleApp::win;
  scribbleMode->setMode(MODE_TEXT);
  app->newClipboard = false;
  auto at = [this](const std::string& s, int cursor){
    return scribbleArea->textActive() && scribbleArea->textCurrent() == s && scribbleArea->textCursor() == cursor;
  };

  // undo takes back a word at a time, redo puts them back
  const int before = dirtyCount();
  tap(Point(130, 100));
  typeChars("one two three");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(at("one two ", 8), "test 26: undo takes back the last word");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(at("one ", 4), "test 26: undo takes back the second word");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(at("", 0) && !win->textBarCanUndo() && win->textBarCanRedo(), "test 26: undo takes back the first word");
  typeKey(SDLK_y, KMOD_CTRL);
  typeKey(SDLK_y, KMOD_CTRL);
  expect(at("one two ", 8), "test 26: redo puts two words back");
  typeKey(SDLK_z, KMOD_CTRL | KMOD_SHIFT);
  expect(at("one two three", 13) && !win->textBarCanRedo(), "test 26: Ctrl+Shift+Z is redo");
  typeKey(SDLK_y, KMOD_CTRL);
  expect(at("one two three", 13), "test 26: redo with nothing to redo changes nothing");
  // a new line and a paste are a step each
  typeKey(SDLK_RETURN);
  SDL_SetClipboardText("pasted\ntext");
  app->pasteClipboard();
  expect(at("one two three\npasted\ntext", 25), "test 26: new line and paste");
  snap("test26_a_typed");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(at("one two three\n", 14), "test 26: undo takes back the paste");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(at("one two three", 13), "test 26: undo takes back the new line");
  // typing after an undo: nothing to redo
  typeChars("!");
  expect(at("one two three!", 14) && !win->textBarCanRedo(), "test 26: a change clears redo");
  // a run of deletions is one step; the command of the toolbar buttons does the same as the keys
  typeKey(SDLK_BACKSPACE);
  typeKey(SDLK_BACKSPACE);
  typeKey(SDLK_BACKSPACE);
  expect(at("one two thr", 11), "test 26: three characters deleted");
  app->doCommand(ID_UNDO);
  expect(at("one two three!", 14), "test 26: undo command takes back the deletions");
  app->doCommand(ID_REDO);
  expect(at("one two thr", 11), "test 26: redo command");
  snap("test26_b_undone");
  // all the way back: the page is as before the tap
  int nsteps = 0;
  while(win->textBarUndoRedo(false) && nsteps < 100) ++nsteps;
  expect(at("", 0) && nsteps == 5 && !win->textBarUndoRedo(false), "test 26: undo down to the start");
  scribbleArea->textEnd();
  expect(dirtyCount() == before && !scribbleArea->textActive(), "test 26: everything undone leaves the page untouched");

  // shortcuts of the application are not taken by the typing bar; editing keys are
  tap(Point(130, 100));
  typeChars("alpha beta");
  expect(!barKey(SDLK_s, KMOD_CTRL) && !barKey(SDLK_s, KMOD_CTRL | KMOD_SHIFT) && !barKey(SDLK_EQUALS, KMOD_CTRL)
      && !barKey(SDLK_o, KMOD_CTRL) && !barKey(SDLK_F1, 0) && !barKey(SDLK_PAGEDOWN, 0) && !barKey(SDLK_b, KMOD_ALT)
      && at("alpha beta", 10), "test 26: shortcuts pass through the typing bar");
  expect(barKey(SDLK_LEFT, KMOD_CTRL) && scribbleArea->textCursor() < 10, "test 26: Ctrl+Left is an editing key");
  expect(barKey(SDLK_a, KMOD_CTRL) && barKey(SDLK_END, 0) && barKey(SDLK_x, 0) && at("alpha beta", 10),
      "test 26: Ctrl+A, End and a letter key are handled by the typing bar");

  // saving puts what was typed in the page and typing goes on, a space at the end of the line included
  typeChars(" ");
  scribbleArea->textCheckpoint();
  expect(at("alpha beta ", 11) && countTyped("alpha") == 1 && countTyped("beta") == 1 && !win->textBarCanUndo(),
      "test 26: after a save the words are in the page and the session goes on");
  const int saved = dirtyCount();
  scribbleArea->textCheckpoint();
  expect(at("alpha beta ", 11) && dirtyCount() == saved, "test 26: a second save with nothing new changes nothing");
  typeChars("gamma");
  expect(at("alpha beta gamma", 16), "test 26: typing goes on after a save");
  typeKey(SDLK_ESCAPE);
  Point beta = typedWordPos("beta"), gamma = typedWordPos("gamma");
  expect(countTyped("alpha") == 1 && countTyped("gamma") == 1 && std::abs(gamma.y - beta.y) < 0.5 && gamma.x > beta.x,
      "test 26: the words typed after a save follow on the same line");

  // Shift with up, down, home and end selects across the lines of the page
  tap(Point(130, 500));
  typeChars("first line");
  typeKey(SDLK_RETURN);
  typeChars("second line");
  typeKey(SDLK_RETURN);
  typeChars("third");
  expect(at("first line\nsecond line\nthird", 28), "test 26: three lines");
  int sa = -1, sb = -1;
  typeKey(SDLK_UP, KMOD_SHIFT);
  int cur = scribbleArea->textCursor();
  expect(scribbleArea->textSelection(&sa, &sb) && sa == cur && sb == 28 && cur > 13 && cur < 20,
      "test 26: Shift+Up selects to the line above");
  typeKey(SDLK_UP, KMOD_SHIFT);
  cur = scribbleArea->textCursor();
  expect(scribbleArea->textSelection(&sa, &sb) && sa == cur && sb == 28 && cur > 2 && cur < 9,
      "test 26: Shift+Up again selects two lines up");
  typeKey(SDLK_UP, KMOD_SHIFT);
  expect(scribbleArea->textSelection(&sa, &sb) && sa == 0 && sb == 28 && scribbleArea->textCursor() == 0
      && at("first line\nsecond line\nthird", 0), "test 26: Shift+Up on the first line selects to the start of the text");
  typeKey(SDLK_DOWN, KMOD_SHIFT);
  expect(scribbleArea->textSelection(&sa, &sb) && sa == 11 && sb == 28 && scribbleArea->textCursor() == 11,
      "test 26: Shift+Down takes a line out of the selection");
  typeKey(SDLK_HOME);
  expect(!scribbleArea->textSelection(&sa, &sb) && scribbleArea->textCursor() == 11, "test 26: Home goes to the start of the line");
  typeKey(SDLK_DOWN);
  typeKey(SDLK_UP);
  typeKey(SDLK_END);
  expect(!scribbleArea->textSelection(&sa, &sb) && scribbleArea->textCursor() == 22, "test 26: End goes to the end of the line");
  typeKey(SDLK_HOME, KMOD_SHIFT);
  expect(scribbleArea->textSelection(&sa, &sb) && sa == 11 && sb == 22 && scribbleArea->textCursor() == 11,
      "test 26: Shift+Home selects the line");
  typeKey(SDLK_DOWN, KMOD_SHIFT);
  expect(scribbleArea->textSelection(&sa, &sb) && sa == 22 && sb == 23, "test 26: Shift+Down across the place where the selection started");
  typeKey(SDLK_END);
  typeKey(SDLK_UP, KMOD_SHIFT);
  typeKey(SDLK_HOME, KMOD_SHIFT);
  expect(scribbleArea->textSelection(&sa, &sb) && sa == 11 && sb == 28, "test 26: lines selected with Shift+Up and Shift+Home");
  typeKey(SDLK_BACKSPACE);
  expect(at("first line\n", 11), "test 26: the selected lines are deleted");
  typeKey(SDLK_z, KMOD_CTRL);
  expect(scribbleArea->textCurrent() == "first line\nsecond line\nthird", "test 26: undo brings the lines back");
  typeKey(SDLK_ESCAPE);
  expect(countTyped("second") == 1 && countTyped("third") == 1, "test 26: the lines in the page");
  scribbleMode->setMode(MODE_STROKE);
  snap("test26_c_done");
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
