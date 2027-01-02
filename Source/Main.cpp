/**
 * @file Main.cpp
 * @brief Application entry point and native OS DocumentWindow shell (RigMatrixApplication).
 *        Uses native window chrome (useNativeTitleBar = true), routes macOS/Windows .rigmatrix
 *        file-open events to MainComponent::openExternalRigFile(), and gates quit through
 *        MainComponent::requestQuitWithSaveCheck() so unsaved live edits are never lost.
 */

#include <JuceHeader.h>
#include "MainComponent.h"
#if JUCE_WINDOWS
 #include <shlobj.h>
#endif

//==============================================================================
/// @brief Top-level JUCEApplication managing single/multi-rig launches and clean shutdown.
class RigMatrixApplication  : public juce::JUCEApplication
{
public:
    //==============================================================================
    RigMatrixApplication() {}

    const juce::String getApplicationName() override       { return ProjectInfo::projectName; }
    const juce::String getApplicationVersion() override    { return ProjectInfo::versionString; }
    bool moreThanOneInstanceAllowed() override             { return true; }

    //==============================================================================
    /// @brief Out-of-process worker isolating VST3/AU discovery so faulty plugins cannot crash RigMatrix.
    struct PluginScanWorker : public juce::ChildProcessWorker
    {
        juce::AudioPluginFormatManager fmtMgr;
        PluginScanWorker()
        {
           #if JUCE_PLUGINHOST_VST3
            fmtMgr.addFormat (std::make_unique<juce::VST3PluginFormat>());
           #endif
           #if JUCE_PLUGINHOST_AU && JUCE_MAC
            fmtMgr.addFormat (std::make_unique<juce::AudioUnitPluginFormat>());
           #endif
        }
        void handleMessageFromCoordinator (const juce::MemoryBlock& mb) override
        {
            juce::MemoryInputStream in (mb, false);
            auto fmtName  = in.readString();
            auto fileOrId = in.readString();
            juce::OwnedArray<juce::PluginDescription> found;
            for (int i = 0; i < fmtMgr.getNumFormats(); ++i)
                if (fmtMgr.getFormat (i)->getName() == fmtName)
                    fmtMgr.getFormat (i)->findAllTypesForFile (found, fileOrId);

            juce::XmlElement res ("SCAN_RESULT");
            for (auto* d : found) if (auto x = d->createXml()) res.addChildElement (x.release());
            juce::MemoryBlock outMb;
            juce::MemoryOutputStream out (outMb, false);
            out.writeString (res.toString());
            sendMessageToCoordinator (outMb);
        }
        void handleConnectionLost() override { juce::JUCEApplication::getInstance()->quit(); }
    };
    std::unique_ptr<PluginScanWorker> scanWorker;

    static juce::File extractRigFileFromCommandLine (const juce::String& cmd)
    {
        auto tokens = juce::StringArray::fromTokens (cmd, true);
        for (const auto& rawTok : tokens) {
            auto clean = rawTok.unquoted().trim();
            if (clean.endsWithIgnoreCase (".rigmatrix")) {
                juce::File f (clean);
                if (f.existsAsFile()) return f;
            }
        }
        return {};
    }

    static void registerWindowsRigMatrixFileAssociation()
    {
       #if JUCE_WINDOWS
        auto exePath = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName();
        if (exePath.isEmpty()) return;

        juce::WindowsRegistry::setValue ("HKEY_CURRENT_USER\\Software\\Classes\\.rigmatrix\\", "RigMatrix.ConcertFile");
        juce::WindowsRegistry::setValue ("HKEY_CURRENT_USER\\Software\\Classes\\.rigmatrix\\Content Type", "application/x-rigmatrix");
        juce::WindowsRegistry::setValue ("HKEY_CURRENT_USER\\Software\\Classes\\RigMatrix.ConcertFile\\", "RigMatrix Concert Rig");
        juce::WindowsRegistry::setValue ("HKEY_CURRENT_USER\\Software\\Classes\\RigMatrix.ConcertFile\\DefaultIcon\\", "\"" + exePath + "\",0");
        juce::WindowsRegistry::setValue ("HKEY_CURRENT_USER\\Software\\Classes\\RigMatrix.ConcertFile\\shell\\open\\command\\", "\"" + exePath + "\" \"%1\"");
        SHChangeNotify (SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
       #endif
    }

    void initialise (const juce::String& commandLine) override
    {
        if (commandLine.contains ("RigMatrixScanPipe")) {
            scanWorker = std::make_unique<PluginScanWorker>();
            if (scanWorker->initialiseFromCommandLine (commandLine, "RigMatrixScanPipe")) return;
        }
        registerWindowsRigMatrixFileAssociation();
        mainWindow.reset (new MainWindow (getApplicationName()));
        auto startupRig = extractRigFileFromCommandLine (commandLine);
        if (startupRig.existsAsFile() && mainWindow != nullptr)
            if (auto* mc = dynamic_cast<MainComponent*> (mainWindow->getContentComponent()))
                juce::MessageManager::callAsync ([mc, startupRig]() { mc->openExternalRigFile (startupRig, true); });
    }

    void shutdown() override
    {
        // Add your application's shutdown code here..

        mainWindow = nullptr; // (deletes our window)
    }

    //==============================================================================
    void systemRequestedQuit() override
    {
        if (mainWindow != nullptr)
            if (auto* mc = dynamic_cast<MainComponent*> (mainWindow->getContentComponent())) { mc->requestQuitWithSaveCheck(); return; }
        quit();
    }

    void anotherInstanceStarted (const juce::String& commandLine) override
    {
        auto externalRig = extractRigFileFromCommandLine (commandLine);
        if (externalRig.existsAsFile() && mainWindow != nullptr) {
            mainWindow->toFront (true);
            if (auto* mc = dynamic_cast<MainComponent*> (mainWindow->getContentComponent()))
                mc->openExternalRigFile (externalRig, false);
        }
    }

    //==============================================================================
    /*
        This class implements the desktop window that contains an instance of
        our MainComponent class.
    */
    class MainWindow    : public juce::DocumentWindow
    {
    public:
        MainWindow (juce::String name)
            : DocumentWindow (name,
                              juce::Desktop::getInstance().getDefaultLookAndFeel()
                                                          .findColour (juce::ResizableWindow::backgroundColourId),
                              DocumentWindow::allButtons)
        {
            setUsingNativeTitleBar (true);
            auto* mc = new MainComponent();
            mc->getWindowBoundsString = [this, mc]() { return isFullScreen() ? mc->savedWindowBoundsString : getWindowStateAsString(); };
            mc->isFullScreenActive = [this]() { return isFullScreen(); };
            mc->onToggleFullScreen = [this]() {
                if (auto* peer = getPeer())
                    peer->setFullScreen (!peer->isFullScreen());
                else
                    setFullScreen (!isFullScreen());
            };
            setContentOwned (mc, true);

           #if ! JUCE_MAC
            setMenuBar (mc);
           #endif

            if (auto svg = juce::Drawable::createFromImageData (BinaryData::RigMatrixIcon_svg, BinaryData::RigMatrixIcon_svgSize)) {
                juce::Image appIcon (juce::Image::ARGB, 256, 256, true);
                juce::Graphics g (appIcon);
                svg->drawWithin (g, appIcon.getBounds().toFloat(), juce::RectanglePlacement::centred, 1.0f);
                setIcon (appIcon);
                if (auto* peer = getPeer())
                    peer->setIcon (appIcon);
            }

           #if JUCE_IOS || JUCE_ANDROID
            setFullScreen (true);
           #else
            setResizable (true, true);
            if (mc->savedWindowBoundsString.isNotEmpty())
                restoreWindowStateFromString (mc->savedWindowBoundsString);
            else
                centreWithSize (getWidth(), getHeight());
           #endif

            setVisible (true);
        }

        ~MainWindow() override
        {
           #if ! JUCE_MAC
            setMenuBar (nullptr);
           #endif
        }

        void closeButtonPressed() override
        {
            // This is called when the user tries to close this window. Here, we'll just
            // ask the app to quit when this happens, but you can change this to do
            // whatever you need.
            JUCEApplication::getInstance()->systemRequestedQuit();
        }

        /* Note: Be careful if you override any DocumentWindow methods - the base
           class uses a lot of them, so by overriding you might break its functionality.
           It's best to do all your work in your content component instead, but if
           you really have to override any DocumentWindow methods, make sure your
           subclass also calls the superclass's method.
        */

    private:
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainWindow)
    };

private:
    std::unique_ptr<MainWindow> mainWindow;
};

//==============================================================================
// This macro generates the main() routine that launches the app.
START_JUCE_APPLICATION (RigMatrixApplication)
